#include <cradle/plugins/pool/aws/status_sync.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][status_sync]";

std::string const client{"client_a"};

// The staleness window of the mirror and of the sync component.
constexpr std::chrono::seconds window{300};

// Returns the settings of the sync component of these tests: the default
// values, with the staleness window of the mirror, and a catch-up receive
// wait of 0 s. The test clock moves only when a test moves it, thus a
// catch-up receive must not wait on the clock.
status_sync_settings
make_settings()
{
    status_sync_settings settings;
    settings.staleness_window = window;
    settings.catch_up_receive_wait = std::chrono::seconds{0};
    return settings;
}

// Makes a record of job id with the given status, version, and attempt.
// The request key is "leaf/" followed by id.
versioned_job_record
make_record(
    job_id const& id,
    job_status status,
    std::uint64_t version,
    std::uint32_t attempt = 1)
{
    versioned_job_record value;
    value.record.id = id;
    value.record.key = "leaf/" + id;
    value.record.pool_name = "sync_pool";
    value.record.status = status;
    value.version = version;
    value.attempt = attempt;
    if (status == job_status::succeeded)
    {
        value.record.output_digest = "digest-of-" + id;
    }
    return value;
}

// A status sync component on a mirror, a fake channel, a fake job store,
// and a manual clock. The job store sends each write to the channel of
// each tracker, through the hub. The sync component applies the messages
// of the channel of this client to the mirror. No test waits on the real
// time: each test moves the clock, and waits for the receive count of the
// channel.
struct sync_fixture
{
    // The clock, the hub, and the job store must outlive the mirror and
    // the sync component, thus they come first.
    test_clock clock;
    test_clock_ref clock_ref{clock};
    std::shared_ptr<fake_channel_hub> hub{
        std::make_shared<fake_channel_hub>(clock)};
    fake_job_store jobs{"sync_jobs"};
    fake_status_channel& channel{hub->channel_for(client)};
    memory_ac_impl ac{"sync_ac"};
    local_status_mirror mirror{"sync_mirror", jobs, window, clock_ref};
    status_sync sync;

    explicit sync_fixture(status_sync_settings settings = make_settings())
        : sync{
            mirror,
            channel,
            jobs,
            ac,
            mirror.persistence(),
            clock_ref,
            settings}
    {
        jobs.set_hub(hub);
    }

    // Each test stops the sync component through shutdown(). This is a
    // second stop for a test that fails before its own stop.
    ~sync_fixture()
    {
        cppcoro::sync_wait(sync.shutdown());
    }

    sync_fixture(sync_fixture const&) = delete;
    sync_fixture&
    operator=(sync_fixture const&)
        = delete;

    // Starts the sync component, and waits until its first live receive
    // waits. The start returns in the loading state. The component then
    // does a catch-up, and goes to live.
    void
    start()
    {
        sync.start();
        REQUIRE(sync.state() != sync_state::stopped);
        REQUIRE(wait_for_sync_state(sync, sync_state::live));
        REQUIRE(channel.wait_for_idle_receive() != 0);
    }

    // Stops the sync component through shutdown().
    void
    stop()
    {
        cppcoro::sync_wait(sync.shutdown());
        REQUIRE(sync.state() == sync_state::stopped);
    }

    // Makes a run of id for this client in the job store, and tracks it in
    // the mirror as confirmed, as aws_pool::submit does.
    void
    start_job(job_id const& id)
    {
        auto const initial{make_record(id, job_status::queued, 1)};
        auto const result{cppcoro::sync_wait(
            jobs.create_run(initial.record.key, initial, client))};
        REQUIRE(result.outcome == create_run_outcome::created);
        cppcoro::sync_wait(
            mirror.track(initial, confirmation_state::confirmed));
    }

    // Writes next into the job store, as the AWS side does.
    void
    write(versioned_job_record const& next)
    {
        REQUIRE(cppcoro::sync_wait(jobs.write_status(next)));
    }

    // Blocks until the sync component applied each message, and waits for
    // the next message.
    void
    wait_idle()
    {
        REQUIRE(channel.wait_for_idle_receive() != 0);
    }

    // Moves the clock by step while a receive waits, and waits until the
    // sync component completed the cycle of that receive.
    void
    advance_one_cycle(std::chrono::seconds step)
    {
        auto const calls{channel.wait_for_idle_receive()};
        REQUIRE(calls != 0);
        clock.advance(step);
        REQUIRE(channel.wait_for_receive_calls(calls + 1));
    }

    std::optional<pool_job_status>
    status(job_id const& id) const
    {
        return mirror.find_job_status("leaf/" + id);
    }

    // Gives the record that the mirror returns for id, decoded.
    std::optional<job_record>
    get(job_id const& id)
    {
        auto const bytes{cppcoro::sync_wait(mirror.get(job_record_key(id)))};
        if (!bytes)
        {
            return std::nullopt;
        }
        return deserialize_job_record(*bytes);
    }

    // Waits until the sync component is in state.
    void
    wait_for_state(sync_state state)
    {
        REQUIRE(wait_for_condition([&] { return sync.state() == state; }));
    }
};

// Requires that the status view of id has the given status, confidence,
// and reason.
void
require_status(
    sync_fixture const& f,
    job_id const& id,
    job_status status,
    status_confidence confidence,
    staleness_reason reason)
{
    auto const view{f.status(id)};
    REQUIRE(view.has_value());
    REQUIRE(view->status == status);
    REQUIRE(view->confidence == confidence);
    REQUIRE(view->reason == reason);
}

} // namespace

// Settings and states

TEST_CASE("status sync: a receive_wait outside 1 to 20 s throws", tag)
{
    test_clock clock;
    test_clock_ref clock_ref{clock};
    auto hub{std::make_shared<fake_channel_hub>(clock)};
    fake_job_store jobs;
    local_status_mirror mirror{"mirror", jobs, window, clock_ref};
    auto& channel{hub->channel_for(client)};

    auto settings{make_settings()};
    for (int const seconds : {0, 21, -1, 60})
    {
        INFO("receive_wait " << seconds << " s");
        settings.receive_wait = std::chrono::seconds{seconds};
        REQUIRE_THROWS_AS(
            status_sync(mirror, channel, jobs, clock_ref, settings),
            std::invalid_argument);
    }
    for (int const seconds : {1, 20})
    {
        INFO("receive_wait " << seconds << " s");
        settings.receive_wait = std::chrono::seconds{seconds};
        status_sync sync{mirror, channel, jobs, clock_ref, settings};
        REQUIRE(sync.state() == sync_state::stopped);
        REQUIRE(sync.settings().receive_wait.count() == seconds);
    }

    // A backoff cap below 1 s throws too.
    settings.receive_wait = std::chrono::seconds{20};
    settings.retry_backoff_cap = std::chrono::seconds{0};
    REQUIRE_THROWS_AS(
        status_sync(mirror, channel, jobs, clock_ref, settings),
        std::invalid_argument);

    // A catch-up receive wait outside 0 to 20 s throws.
    settings.retry_backoff_cap = std::chrono::seconds{60};
    for (int const seconds : {-1, 21})
    {
        INFO("catch_up_receive_wait " << seconds << " s");
        settings.catch_up_receive_wait = std::chrono::seconds{seconds};
        REQUIRE_THROWS_AS(
            status_sync(mirror, channel, jobs, clock_ref, settings),
            std::invalid_argument);
    }
    for (int const seconds : {0, 20})
    {
        INFO("catch_up_receive_wait " << seconds << " s");
        settings.catch_up_receive_wait = std::chrono::seconds{seconds};
        status_sync sync{mirror, channel, jobs, clock_ref, settings};
        REQUIRE(sync.settings().catch_up_receive_wait.count() == seconds);
    }
}

TEST_CASE("status sync: start and shutdown change the state", tag)
{
    sync_fixture f;
    REQUIRE(f.sync.state() == sync_state::stopped);

    // A shutdown of a stopped component does nothing.
    f.stop();

    // The thread receives from the channel of this client, with the
    // configured wait.
    f.start();
    REQUIRE(f.channel.receive_calls() >= 1);

    // A second start does nothing: the component stays live.
    f.sync.start();
    REQUIRE(f.sync.state() == sync_state::live);

    // The shutdown interrupts the receive that waits. The clock does not
    // move.
    f.stop();
    f.stop();

    // The component can start again after a shutdown.
    f.start();
    f.stop();
}

// Status mirror (second part)

TEST_CASE(
    "status mirror: the mirror reaches terminal through the channel", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-t");
    f.wait_idle();

    f.write(make_record("job-t", job_status::running, 2));
    f.wait_idle();
    require_status(
        f,
        "job-t",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);

    f.write(make_record("job-t", job_status::succeeded, 3));
    f.wait_idle();
    require_status(
        f,
        "job-t",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    auto const record{f.get("job-t")};
    REQUIRE(record.has_value());
    REQUIRE(record->status == job_status::succeeded);
    REQUIRE(record->output_digest == "digest-of-job-t");

    // The sync component acknowledged each message after it applied it.
    REQUIRE(f.channel.delivered_count() == 3);
    REQUIRE(f.channel.acknowledged_count() == 3);
    REQUIRE(f.channel.pending() == 0);

    // The mirror read no remote state, and no sweep was due.
    REQUIRE(f.jobs.get_record_calls() == 0);
    REQUIRE(f.jobs.get_records_calls() == 0);
    f.stop();
}

TEST_CASE("status mirror: duplicate and older messages are discarded", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-d");
    f.wait_idle();

    // The running message comes two times. The channel gives the three
    // messages in the opposite order: succeeded, then running two times.
    f.channel.duplicate_next(1);
    f.channel.reorder_window(3);
    f.write(make_record("job-d", job_status::running, 2));
    f.write(make_record("job-d", job_status::succeeded, 3));
    f.wait_idle();

    // The terminal status did not change.
    require_status(
        f,
        "job-d",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-d")->status == job_status::succeeded);
    // A discarded message is accepted, thus acknowledged.
    REQUIRE(f.channel.delivered_count() == 4);
    REQUIRE(f.channel.acknowledged_count() == 4);
    f.stop();
}

TEST_CASE("status mirror: a message of an untracked job is acknowledged", tag)
{
    sync_fixture f;
    f.start();
    f.channel.send(make_record("job-u", job_status::running, 2));
    f.wait_idle();

    REQUIRE(f.channel.acknowledged_count() == 1);
    REQUIRE_FALSE(f.status("job-u").has_value());
    REQUIRE_FALSE(
        cppcoro::sync_wait(f.mirror.exists(job_record_key("job-u"))));
    f.stop();
}

TEST_CASE("status mirror: the sweep recovers a dropped message", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-s");
    f.write(make_record("job-s", job_status::running, 2));
    f.wait_idle();

    // The channel loses the terminal message. The mirror stays at running.
    f.channel.drop_next(1);
    f.write(make_record("job-s", job_status::succeeded, 3));
    REQUIRE(f.channel.dropped_count() == 1);
    f.wait_idle();
    require_status(
        f,
        "job-s",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.jobs.get_records_calls() == 0);

    // After the reconciliation interval, the sweep reads the record from
    // the job store, and applies it.
    f.advance_one_cycle(f.sync.settings().reconcile_interval);
    require_status(
        f,
        "job-s",
        job_status::succeeded,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-s")->output_digest == "digest-of-job-s");
    REQUIRE(f.jobs.get_records_calls() == 1);
    REQUIRE(f.jobs.get_record_calls() == 0);
    f.stop();
}

TEST_CASE(
    "status mirror: one sweep reads reconcile_batch_max jobs or less", tag)
{
    auto settings{make_settings()};
    settings.reconcile_batch_max = 2;
    sync_fixture f{settings};
    f.start();
    for (job_id const id : {"job-a", "job-b", "job-c"})
    {
        f.start_job(id);
        f.write(make_record(id, job_status::running, 2));
    }
    f.wait_idle();

    // The channel loses each terminal message.
    f.channel.drop_next(3);
    for (job_id const id : {"job-a", "job-b", "job-c"})
    {
        f.write(make_record(id, job_status::succeeded, 3));
    }
    REQUIRE(f.channel.dropped_count() == 3);

    // The first sweep recovers two jobs. The second sweep continues after
    // the last job of the first sweep.
    f.advance_one_cycle(settings.reconcile_interval);
    REQUIRE(f.jobs.get_records_calls() == 1);
    REQUIRE(f.status("job-a")->status == job_status::succeeded);
    REQUIRE(f.status("job-b")->status == job_status::succeeded);
    REQUIRE(f.status("job-c")->status == job_status::running);

    f.advance_one_cycle(settings.reconcile_interval);
    REQUIRE(f.jobs.get_records_calls() == 2);
    REQUIRE(f.status("job-c")->status == job_status::succeeded);
    REQUIRE(f.mirror.tracked_non_terminal().empty());
    f.stop();
}

// AWS-side outage

TEST_CASE(
    "aws-side outage: a short disconnect keeps the entries readable", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-o");
    f.wait_idle();

    // The receive fails. The entries become unconfirmed, with the reason
    // disconnected. Inside the staleness window, they stay readable.
    f.channel.disconnect();
    f.wait_for_state(sync_state::disconnected);
    require_status(
        f,
        "job-o",
        job_status::queued,
        status_confidence::possibly_stale,
        staleness_reason::disconnected);
    REQUIRE(f.get("job-o")->status == job_status::queued);

    f.clock.advance(std::chrono::seconds{60});
    REQUIRE(f.sync.state() == sync_state::disconnected);
    require_status(
        f,
        "job-o",
        job_status::queued,
        status_confidence::possibly_stale,
        staleness_reason::disconnected);
    REQUIRE(f.get("job-o")->status == job_status::queued);

    // A write during the outage stays in the channel.
    f.write(make_record("job-o", job_status::running, 2));
    REQUIRE(f.channel.pending() == 1);
    REQUIRE(f.status("job-o")->status == job_status::queued);

    // The channel reconnects. After the backoff, the next receive gives
    // the held message. The sync component applies it, and the entries
    // are confirmed again.
    f.channel.reconnect();
    REQUIRE(advance_until_idle_receive(
        f.clock, f.channel, std::chrono::seconds{10}));
    REQUIRE(f.sync.state() == sync_state::live);
    require_status(
        f,
        "job-o",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.jobs.get_record_calls() == 0);
    f.stop();
}

TEST_CASE(
    "aws-side outage: a long disconnect gives aws_status_stale_error", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-l");
    f.start_job("job-done");
    f.write(make_record("job-done", job_status::succeeded, 2));
    f.wait_idle();

    f.channel.disconnect();
    f.wait_for_state(sync_state::disconnected);
    f.clock.advance(window);

    // A non-terminal entry gives a backend error. The status view shows
    // the unknown confidence, and keeps the status.
    REQUIRE_THROWS_AS(f.get("job-l"), aws_status_stale_error);
    require_status(
        f,
        "job-l",
        job_status::queued,
        status_confidence::unknown,
        staleness_reason::disconnected);

    // A terminal entry stays readable.
    REQUIRE(f.get("job-done")->status == job_status::succeeded);
    require_status(
        f,
        "job-done",
        job_status::succeeded,
        status_confidence::possibly_stale,
        staleness_reason::disconnected);

    // The shutdown ends the backoff wait.
    f.stop();
}

TEST_CASE(
    "aws-side outage: expired credentials give the credentials error", tag)
{
    sync_fixture f;
    f.start();
    f.start_job("job-c");
    f.wait_idle();

    // Expired credentials put the component in degraded at once. Inside
    // the staleness window, the entries stay readable.
    f.channel.expire_credentials();
    f.wait_for_state(sync_state::degraded);
    require_status(
        f,
        "job-c",
        job_status::queued,
        status_confidence::possibly_stale,
        staleness_reason::credentials_expired);
    REQUIRE(f.get("job-c")->status == job_status::queued);

    f.clock.advance(window);
    REQUIRE_THROWS_AS(f.get("job-c"), aws_credentials_expired_error);
    f.stop();
}

TEST_CASE("aws-side outage: the retry backoff doubles up to the cap", tag)
{
    auto settings{make_settings()};
    settings.retry_backoff_cap = std::chrono::seconds{4};
    sync_fixture f{settings};
    f.start();
    auto const calls{f.channel.receive_calls()};

    // Each failed receive is followed by a wait on the clock: 1, 2, 4,
    // then 4 seconds. The test moves the clock only after the wait
    // started, thus the deadline of the wait is fixed.
    f.channel.disconnect();
    // The state changes after the receive that waited ended. Thus, the
    // next clock waiter is the backoff wait.
    f.wait_for_state(sync_state::disconnected);
    int const steps[] = {1, 2, 4, 4, 4};
    std::size_t expected{calls};
    for (int const step : steps)
    {
        INFO("backoff step " << step << " s");
        REQUIRE(f.clock.wait_for_waiters(1));
        f.clock.advance(std::chrono::seconds{step});
        ++expected;
        REQUIRE(f.channel.wait_for_receive_calls(expected));
    }
    REQUIRE(f.sync.state() == sync_state::disconnected);
    f.stop();
}
