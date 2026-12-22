#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <string>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>

#include "aws_pool_test_helpers.h"
#include "resync_fixture.h"

using namespace cradle;

// Resynchronization and durable state (detailed design section 6.6, catch-
// up steps 1 to 5). Each test restarts the client process on the same
// durable store, or makes the AWS side change the channel. No test waits
// on the real time.

namespace {

char const tag[] = "[plugins][pool][aws][status_sync][resync]";

// Writes next into the job store from the thread of the sync component.
// Catch2 assertions are not safe on that thread, thus a failed write sets
// failed.
void
write_from_hook(
    fake_job_store& jobs,
    versioned_job_record const& next,
    std::atomic<bool>& failed)
{
    if (!cppcoro::sync_wait(jobs.write_status(next)))
    {
        failed.store(true);
    }
}

} // namespace

TEST_CASE(
    "resynchronization: a restart on the same durable store gives back the "
    "jobs",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-b");
    f.start_job("job-c");
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.write(make_resync_record("job-b", job_status::succeeded, 2));
    f.wait_idle();

    // A new client process on the same durable store. Before its start,
    // the mirror holds no entry.
    f.restart_process();
    REQUIRE_FALSE(f.status("job-a").has_value());
    auto const reads{f.jobs.get_records_calls()};

    // The start loads the persisted entries, and does a catch-up.
    f.start();
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    require_resync_status(
        f,
        "job-b",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    require_resync_status(
        f,
        "job-c",
        job_status::queued,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-b")->output_digest == "digest-of-job-b");

    // The generation and the offline time permit the buffered path. Thus,
    // the catch-up read no snapshot, and no poll read the job store.
    REQUIRE(f.jobs.get_records_calls() == reads);
    REQUIRE(f.jobs.get_record_calls() == 0);
    f.stop();
}

TEST_CASE(
    "resynchronization: the buffered path applies the changes held while "
    "offline",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();
    f.close_process();

    // While the client process is down, the AWS side writes two changes.
    // The channel holds them until a receive.
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.write(make_resync_record("job-a", job_status::succeeded, 3));
    REQUIRE(f.channel.pending() == 2);

    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    f.start();

    require_resync_status(
        f,
        "job-a",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-a")->output_digest == "digest-of-job-a");
    // The sync component applied and acknowledged the held messages, and
    // read no snapshot.
    REQUIRE(f.channel.pending() == 0);
    REQUIRE(f.jobs.get_records_calls() == reads);
    REQUIRE(f.jobs.get_record_calls() == 0);
    f.stop();
}

TEST_CASE(
    "resynchronization: a recreated channel gives the snapshot path", tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-b");
    f.wait_idle();
    f.close_process();

    // While the client process is down, the AWS side writes two changes,
    // and then makes the channel again. The channel loses the messages.
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.write(make_resync_record("job-b", job_status::succeeded, 2));
    f.channel.recreate();
    REQUIRE(f.channel.pending() == 0);

    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    f.start();

    // The generation changed. Thus, the catch-up read one snapshot, which
    // gave the changes that the channel lost.
    REQUIRE(f.jobs.get_records_calls() == reads + 1);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    require_resync_status(
        f,
        "job-b",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-b")->output_digest == "digest-of-job-b");
    REQUIRE(f.jobs.get_record_calls() == 0);
    f.stop();
}

TEST_CASE("resynchronization: the offline window selects the path", tag)
{
    resync_fixture f;
    REQUIRE(f.settings.offline_window == std::chrono::hours{72});
    f.start();
    f.start_job("job-a");
    f.wait_idle();
    f.close_process();
    f.write(make_resync_record("job-a", job_status::running, 2));

    // The persisted time of the last confirmation gives the offline time.
    std::size_t expected_snapshots{0};
    SECTION("an offline time inside the window gives the buffered path")
    {
        f.set_offline_time(std::chrono::hours{71});
        expected_snapshots = 0;
    }
    SECTION("an offline time beyond the window gives the snapshot path")
    {
        f.set_offline_time(std::chrono::hours{73});
        expected_snapshots = 1;
    }

    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    f.start();
    REQUIRE(f.jobs.get_records_calls() == reads + expected_snapshots);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.channel.pending() == 0);
    f.stop();
}

TEST_CASE(
    "resynchronization: an unreadable entry gives the snapshot path", tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-b");
    f.wait_idle();
    f.close_process();
    f.write(make_resync_record("job-b", job_status::running, 2));

    // A crash damaged the persisted entry of job-a. The index still lists
    // the job.
    cppcoro::sync_wait(f.durable.put(
        tracked_job_entry_key(resync_pool, "job-a"), make_blob("torn")));

    f.open_process();
    auto const batches_before{f.jobs.get_records_batch_sizes().size()};
    f.start();

    // The generation and the offline time permit the buffered path, but
    // the load gave an unreadable entry. Thus, the catch-up read one
    // snapshot of the unreadable job and of the tracked job.
    auto const batches{f.jobs.get_records_batch_sizes()};
    REQUIRE(batches.size() == batches_before + 1);
    REQUIRE(batches.back() == 2);
    require_resync_status(
        f,
        "job-a",
        job_status::queued,
        status_confidence::confirmed,
        staleness_reason::none);
    require_resync_status(
        f,
        "job-b",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-a")->status == job_status::queued);
    f.stop();
}

TEST_CASE("resynchronization: no change is lost in the hand-over", tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-b");
    f.wait_idle();
    f.close_process();
    f.channel.recreate();

    // A change that the first receive of the catch-up holds.
    f.write(make_resync_record("job-b", job_status::running, 2));

    // Two changes that the AWS side writes after the snapshot read, and
    // before the drain. The snapshot does not have them.
    std::atomic<bool> hook_ran{false};
    std::atomic<bool> write_failed{false};
    f.hooked.after_next_get_records([&] {
        write_from_hook(
            f.jobs,
            make_resync_record("job-a", job_status::running, 2),
            write_failed);
        write_from_hook(
            f.jobs,
            make_resync_record("job-a", job_status::succeeded, 3),
            write_failed);
        hook_ran.store(true);
    });

    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    f.start();
    REQUIRE(hook_ran.load());
    REQUIRE_FALSE(write_failed.load());
    REQUIRE(f.jobs.get_records_calls() == reads + 1);

    // The drain applied the held change and the later changes.
    require_resync_status(
        f,
        "job-a",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-a")->output_digest == "digest-of-job-a");
    require_resync_status(
        f,
        "job-b",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.channel.pending() == 0);
    f.stop();
}

TEST_CASE(
    "resynchronization: an absent record with an action cache hit gives "
    "succeeded",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();
    f.close_process();

    // While the client process is down, the job ends on the AWS side. The
    // result is in the action cache. Then the record expires, and the AWS
    // side makes the channel again.
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.write(make_resync_record("job-a", job_status::succeeded, 3));
    cppcoro::sync_wait(f.ac.put("leaf/job-a", "digest-from-ac"));
    REQUIRE(f.jobs.expire_record("job-a"));
    f.channel.recreate();

    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    auto const creates{f.jobs.create_run_calls()};
    f.start();

    // The snapshot found no record. The action cache hit gives succeeded
    // with the digest of the action cache.
    REQUIRE(f.jobs.get_records_calls() == reads + 1);
    require_resync_status(
        f,
        "job-a",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    auto const record{f.get("job-a")};
    REQUIRE(record.has_value());
    REQUIRE(record->status == job_status::succeeded);
    REQUIRE(record->output_digest == "digest-from-ac");
    auto const entry{f.mirror->find_entry("job-a")};
    REQUIRE(entry.has_value());
    REQUIRE_FALSE(entry->lost);
    REQUIRE(f.mirror->tracked_non_terminal().empty());
    // The client made no new run.
    REQUIRE(f.jobs.create_run_calls() == creates);
    f.stop();
}

TEST_CASE(
    "resynchronization: an absent record with an action cache miss gives "
    "job_record_lost_error",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-b");
    f.wait_idle();
    f.close_process();

    // The record of job-a expires, and the action cache has no result for
    // it. The AWS side makes the channel again.
    REQUIRE(f.jobs.expire_record("job-a"));
    f.channel.recreate();

    f.open_process();
    f.start();

    // The job is lost. A read of its record throws, and the status view
    // shows the unknown confidence. The other job is confirmed.
    auto const entry{f.mirror->find_entry("job-a")};
    REQUIRE(entry.has_value());
    REQUIRE(entry->lost);
    REQUIRE_THROWS_AS(f.get("job-a"), job_record_lost_error);
    auto const lost{f.status("job-a")};
    REQUIRE(lost.has_value());
    REQUIRE(lost->status == job_status::queued);
    REQUIRE(lost->confidence == status_confidence::unknown);
    require_resync_status(
        f,
        "job-b",
        job_status::queued,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.mirror->tracked_non_terminal() == std::vector<job_id>{"job-b"});
    REQUIRE(f.sync->state() == sync_state::live);
    f.stop();
}

TEST_CASE(
    "resynchronization: a snapshot reads more than 100 jobs in batches of "
    "100",
    tag)
{
    resync_fixture f;
    REQUIRE(status_sync::snapshot_batch_max == 100);
    std::size_t const job_count{250};
    auto const id_of
        = [](std::size_t i) { return fmt::format("job-{:03}", i); };
    f.start();
    for (std::size_t i = 0; i != job_count; ++i)
    {
        f.start_job(id_of(i));
    }
    f.wait_idle();
    f.close_process();

    // Changes in the first, the second, and the third batch. The recreate
    // loses the messages.
    std::vector<std::size_t> const changed{0, 99, 100, 199, 200, 249};
    for (auto const i : changed)
    {
        f.write(make_resync_record(id_of(i), job_status::running, 2));
    }
    f.channel.recreate();

    f.open_process();
    auto const batches_before{f.jobs.get_records_batch_sizes().size()};
    auto const started_at{f.clock.now()};
    f.start();

    auto const batches{f.jobs.get_records_batch_sizes()};
    REQUIRE(
        std::vector<std::size_t>(
            batches.begin() + static_cast<std::ptrdiff_t>(batches_before),
            batches.end())
        == std::vector<std::size_t>{100, 100, 50});
    for (std::size_t i = 0; i != job_count; ++i)
    {
        INFO("job " << id_of(i));
        bool const is_changed{
            std::find(changed.begin(), changed.end(), i) != changed.end()};
        require_resync_status(
            f,
            id_of(i),
            is_changed ? job_status::running : job_status::queued,
            status_confidence::confirmed,
            staleness_reason::none);
    }
    // The catch-up took no time on the clock, which is inside
    // resync_bound.
    REQUIRE(f.clock.now() - started_at <= f.settings.resync_bound);
    f.stop();
}

TEST_CASE(
    "resynchronization: a catch-up that exceeds resync_bound fails and is "
    "tried again",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();
    f.close_process();
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.channel.recreate();

    // The snapshot read takes more than resync_bound on the clock.
    f.hooked.after_next_get_records([&] {
        f.clock.advance(f.settings.resync_bound + std::chrono::seconds{1});
    });
    f.open_process();
    auto const reads{f.jobs.get_records_calls()};
    f.sync->start();

    // The catch-up fails, and the entries stay unconfirmed.
    f.wait_for_state(sync_state::disconnected);
    REQUIRE(f.jobs.get_records_calls() == reads + 1);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::possibly_stale,
        staleness_reason::disconnected);

    // After the backoff, the next catch-up completes inside the bound.
    REQUIRE(advance_until_idle_receive(
        f.clock, f.channel, std::chrono::seconds{10}));
    REQUIRE(f.sync->state() == sync_state::live);
    REQUIRE(f.jobs.get_records_calls() == reads + 2);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    f.stop();
}

TEST_CASE(
    "resynchronization: restart after a recreate of the channel reads a "
    "snapshot",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();

    // The channel loses a change, and the AWS side makes the channel
    // again. The client then calls restart(), with no new process.
    f.channel.drop_next(1);
    f.write(make_resync_record("job-a", job_status::running, 2));
    f.channel.recreate();
    auto const reads{f.jobs.get_records_calls()};
    cppcoro::sync_wait(f.sync->restart());
    REQUIRE(f.sync->state() != sync_state::stopped);

    f.wait_for_state(sync_state::live);
    f.wait_idle();
    REQUIRE(f.jobs.get_records_calls() == reads + 1);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    f.stop();
}
