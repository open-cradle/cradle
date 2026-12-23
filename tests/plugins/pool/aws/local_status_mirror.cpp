#include <cradle/plugins/pool/aws/local_status_mirror.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/pool_registration.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "fault_injecting_mutable_store.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][local_status_mirror]";

std::chrono::seconds const window{60};

// Makes a record of job id with the given status, version, and attempt.
// The request key is "leaf/" followed by id.
versioned_job_record
make_record(
    job_id const& id,
    job_status status,
    std::uint64_t version = 1,
    std::uint32_t attempt = 1)
{
    versioned_job_record value;
    value.record.id = id;
    value.record.key = "leaf/" + id;
    value.record.pool_name = "mirror_pool";
    value.record.status = status;
    value.version = version;
    value.attempt = attempt;
    if (status == job_status::failed)
    {
        value.record.error = "provider error of " + id;
        value.failure_kind = job_failure_kind::provider_error;
    }
    return value;
}

// A mirror on a fake job store and a manual clock. The mirror has no
// remote state. The job store does not push into the mirror.
struct mirror_fixture
{
    // The clock and the job store must outlive the mirror, thus they come
    // first.
    test_clock clock;
    test_clock_ref clock_ref{clock};
    fake_job_store jobs{"mirror_jobs"};
    local_status_mirror mirror{"mirror", jobs, window, clock_ref};

    // Gives the record that get() returns for id, decoded.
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

    void
    track(versioned_job_record seed, confirmation_state confirmation)
    {
        cppcoro::sync_wait(mirror.track(std::move(seed), confirmation));
    }

    apply_outcome
    apply(versioned_job_record next)
    {
        return cppcoro::sync_wait(mirror.apply(std::move(next)));
    }

    bool
    exists(job_id const& id)
    {
        return cppcoro::sync_wait(mirror.exists(job_record_key(id)));
    }

    std::optional<pool_job_status>
    status(job_id const& id) const
    {
        return mirror.find_job_status("leaf/" + id);
    }

    // Writes record into the job store as a new run. The store does not
    // push into the mirror.
    void
    store_run(versioned_job_record const& record)
    {
        auto const result{cppcoro::sync_wait(
            jobs.create_run(record.record.key, record, "client_a"))};
        REQUIRE(result.outcome == create_run_outcome::created);
    }
};

// Requires that the mirror gives id with the given status.
void
require_status(mirror_fixture& f, job_id const& id, job_status status)
{
    auto const record{f.get(id)};
    REQUIRE(record.has_value());
    REQUIRE(record->id == id);
    REQUIRE(record->status == status);
}

// Requires that the status view of id has the given confidence and reason.
void
require_confidence(
    mirror_fixture const& f,
    job_id const& id,
    status_confidence confidence,
    staleness_reason reason)
{
    auto const status{f.status(id)};
    REQUIRE(status.has_value());
    REQUIRE(status->confidence == confidence);
    REQUIRE(status->reason == reason);
}

} // namespace

// Ordering

TEST_CASE("mirror ordering: a duplicate or older record is discarded", tag)
{
    mirror_fixture f;
    auto const held{make_record("job-a", job_status::running, 3)};
    f.track(held, confirmation_state::confirmed);

    REQUIRE(f.apply(held) == apply_outcome::discarded_not_later);
    REQUIRE(
        f.apply(make_record("job-a", job_status::succeeded, 3))
        == apply_outcome::discarded_not_later);
    REQUIRE(
        f.apply(make_record("job-a", job_status::queued, 2))
        == apply_outcome::discarded_not_later);
    REQUIRE(
        f.apply(make_record("job-a", job_status::failed, 1, 4))
        == apply_outcome::discarded_not_later);
    // The held record did not change.
    require_status(f, "job-a", job_status::running);

    // A later record is applied.
    REQUIRE(
        f.apply(make_record("job-a", job_status::succeeded, 4))
        == apply_outcome::applied);
    require_status(f, "job-a", job_status::succeeded);
}

TEST_CASE("mirror ordering: a held terminal status is not replaced", tag)
{
    auto const terminal = GENERATE(
        job_status::succeeded, job_status::failed, job_status::cancelled);
    auto const next_status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    mirror_fixture f;

    SECTION("a tracked terminal record")
    {
        f.track(
            make_record("job-t", terminal, 5, 2),
            confirmation_state::confirmed);
        REQUIRE(
            f.apply(make_record("job-t", next_status, 6, 2))
            == apply_outcome::discarded_terminal);
        REQUIRE(
            f.apply(make_record("job-t", next_status, 6, 3))
            == apply_outcome::discarded_terminal);
        REQUIRE(
            f.apply(make_record("job-t", next_status, 4, 1))
            == apply_outcome::discarded_terminal);
    }
    SECTION("an applied terminal record")
    {
        f.track(
            make_record("job-t", job_status::running, 4),
            confirmation_state::confirmed);
        REQUIRE(
            f.apply(make_record("job-t", terminal, 5, 2))
            == apply_outcome::applied);
        REQUIRE(
            f.apply(make_record("job-t", next_status, 6, 3))
            == apply_outcome::discarded_terminal);
    }
    require_status(f, "job-t", terminal);
    auto const status{f.status("job-t")};
    REQUIRE(status.has_value());
    REQUIRE(status->attempt == 2);
}

TEST_CASE("mirror ordering: a record of an unknown job is not tracked", tag)
{
    mirror_fixture f;

    REQUIRE(
        f.apply(make_record("job-u", job_status::running, 2))
        == apply_outcome::not_tracked);
    // The apply did not add an entry.
    REQUIRE_FALSE(f.exists("job-u"));
    REQUIRE_FALSE(f.status("job-u").has_value());
    REQUIRE(f.mirror.tracked_non_terminal().empty());

    // A job that untrack() removed is also not tracked.
    f.track(
        make_record("job-r", job_status::queued),
        confirmation_state::confirmed);
    f.mirror.untrack("job-r");
    REQUIRE(
        f.apply(make_record("job-r", job_status::running, 2))
        == apply_outcome::not_tracked);
    REQUIRE_FALSE(f.exists("job-r"));
}

TEST_CASE("mirror ordering: an applied record makes the entry confirmed", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-c", job_status::queued),
        confirmation_state::unconfirmed);
    require_confidence(
        f,
        "job-c",
        status_confidence::possibly_stale,
        staleness_reason::restarted);

    // A discarded record does not confirm the entry.
    REQUIRE(
        f.apply(make_record("job-c", job_status::running, 1))
        == apply_outcome::discarded_not_later);
    require_confidence(
        f,
        "job-c",
        status_confidence::possibly_stale,
        staleness_reason::restarted);

    REQUIRE(
        f.apply(make_record("job-c", job_status::running, 2))
        == apply_outcome::applied);
    require_confidence(
        f, "job-c", status_confidence::confirmed, staleness_reason::none);

    // A requeue: queued, at the next attempt and the next version.
    auto requeue{make_record("job-c", job_status::queued, 3, 2)};
    requeue.wait_reason = "retry";
    REQUIRE(f.apply(requeue) == apply_outcome::applied);
    auto const status{f.status("job-c")};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::queued);
    REQUIRE(status->attempt == 2);
    REQUIRE(status->wait_reason == std::optional<std::string>{"retry"});
}

// Status mirror (first part)

TEST_CASE("status mirror: an untracked id reads through one time", tag)
{
    mirror_fixture f;
    f.store_run(make_record("job-rt", job_status::queued));
    REQUIRE(f.jobs.get_record_calls() == 0);

    require_status(f, "job-rt", job_status::queued);
    REQUIRE(f.jobs.get_record_calls() == 1);

    // The mirror now holds the record as a confirmed entry.
    REQUIRE(f.exists("job-rt"));
    require_confidence(
        f, "job-rt", status_confidence::confirmed, staleness_reason::none);
    auto const live{f.mirror.tracked_non_terminal()};
    REQUIRE(live == std::vector<job_id>{"job-rt"});

    // A change in the store does not reach the mirror through get(). The
    // second get() reads the held entry and adds no get_record call.
    REQUIRE(cppcoro::sync_wait(
        f.jobs.write_status(make_record("job-rt", job_status::running, 2))));
    require_status(f, "job-rt", job_status::queued);
    REQUIRE(f.jobs.get_record_calls() == 1);
}

TEST_CASE("status mirror: an absent record gives no value", tag)
{
    mirror_fixture f;

    REQUIRE_FALSE(f.get("job-absent").has_value());
    REQUIRE(f.jobs.get_record_calls() == 1);
    // The mirror did not add an entry.
    REQUIRE_FALSE(f.exists("job-absent"));
    REQUIRE_FALSE(f.status("job-absent").has_value());
}

TEST_CASE("status mirror: an id that untrack removed is not read", tag)
{
    mirror_fixture f;
    auto const record{make_record("job-x", job_status::running, 2)};
    // The store holds the record. Thus, a read would find it.
    f.store_run(record);

    SECTION("a tracked id")
    {
        f.track(record, confirmation_state::confirmed);
        f.mirror.untrack("job-x");
    }
    SECTION("an id that the mirror did not track")
    {
        f.mirror.untrack("job-x");
    }

    REQUIRE_FALSE(f.get("job-x").has_value());
    REQUIRE(f.jobs.get_record_calls() == 0);
    REQUIRE_FALSE(f.exists("job-x"));
    REQUIRE_FALSE(f.status("job-x").has_value());

    // A new track() of the job makes it readable again.
    f.track(record, confirmation_state::confirmed);
    require_status(f, "job-x", job_status::running);
    REQUIRE(f.jobs.get_record_calls() == 0);
}

TEST_CASE("status mirror: a tracked entry causes no get_record call", tag)
{
    auto const status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    auto const confirmation = GENERATE(
        confirmation_state::confirmed, confirmation_state::unconfirmed);
    // The store holds no record. Thus, a value from get() comes from the
    // mirror.
    mirror_fixture f;
    f.track(make_record("job-l", status, 7), confirmation);

    for (int i = 0; i < 3; ++i)
    {
        require_status(f, "job-l", status);
    }
    REQUIRE(f.exists("job-l"));
    REQUIRE(f.jobs.get_record_calls() == 0);
    REQUIRE(f.jobs.get_records_calls() == 0);
}

TEST_CASE("status mirror: a key that is not a job key gives no value", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-k", job_status::running),
        confirmation_state::confirmed);

    for (std::string const& key :
         {std::string{},
          job_record_key(job_id{}),
          std::string{"leaf/job-k"},
          std::string{"other/job-k"}})
    {
        INFO("key " << key);
        REQUIRE_FALSE(cppcoro::sync_wait(f.mirror.get(key)).has_value());
        REQUIRE_FALSE(cppcoro::sync_wait(f.mirror.exists(key)));
    }
    REQUIRE(f.jobs.get_record_calls() == 0);
}

// Staleness

TEST_CASE("staleness: an unconfirmed entry is possibly stale in window", tag)
{
    auto const status = GENERATE(job_status::queued, job_status::running);
    mirror_fixture f;
    f.track(make_record("job-s", status, 2), confirmation_state::confirmed);
    require_confidence(
        f, "job-s", status_confidence::confirmed, staleness_reason::none);

    f.mirror.mark_all_unconfirmed(staleness_reason::disconnected);
    require_confidence(
        f,
        "job-s",
        status_confidence::possibly_stale,
        staleness_reason::disconnected);
    require_status(f, "job-s", status);

    // One step before the end of the window, the entry is still readable.
    f.clock.advance(window - std::chrono::milliseconds{1});
    require_status(f, "job-s", status);
    require_confidence(
        f,
        "job-s",
        status_confidence::possibly_stale,
        staleness_reason::disconnected);
    REQUIRE(f.jobs.get_record_calls() == 0);
}

TEST_CASE("staleness: an entry unconfirmed for the window is stale", tag)
{
    auto const status = GENERATE(job_status::queued, job_status::running);
    auto const reason = GENERATE(
        staleness_reason::disconnected,
        staleness_reason::resynchronizing,
        staleness_reason::restarted);
    mirror_fixture f;
    f.track(make_record("job-s", status, 2), confirmation_state::confirmed);
    f.mirror.mark_all_unconfirmed(reason);

    f.clock.advance(window);
    REQUIRE_THROWS_AS(f.get("job-s"), aws_status_stale_error);
    require_confidence(f, "job-s", status_confidence::unknown, reason);
    // The entry stays tracked. The mirror does not read the store.
    REQUIRE(f.exists("job-s"));
    REQUIRE(f.jobs.get_record_calls() == 0);

    // A longer time gives the same result.
    f.clock.advance(window * 10);
    REQUIRE_THROWS_AS(f.get("job-s"), aws_status_stale_error);
}

TEST_CASE("staleness: expired credentials give the credentials error", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-e", job_status::running, 2),
        confirmation_state::confirmed);

    SECTION("the first reason is credentials_expired")
    {
        f.mirror.mark_all_unconfirmed(staleness_reason::credentials_expired);
        f.clock.advance(window);
    }
    SECTION("a later reason keeps the start of the window")
    {
        f.mirror.mark_all_unconfirmed(staleness_reason::disconnected);
        f.clock.advance(window - std::chrono::seconds{1});
        f.mirror.mark_all_unconfirmed(staleness_reason::credentials_expired);
        require_confidence(
            f,
            "job-e",
            status_confidence::possibly_stale,
            staleness_reason::credentials_expired);
        f.clock.advance(std::chrono::seconds{1});
    }

    REQUIRE_THROWS_AS(f.get("job-e"), aws_credentials_expired_error);
    require_confidence(
        f,
        "job-e",
        status_confidence::unknown,
        staleness_reason::credentials_expired);
}

TEST_CASE("staleness: a terminal entry stays readable when unconfirmed", tag)
{
    auto const terminal = GENERATE(
        job_status::succeeded, job_status::failed, job_status::cancelled);
    auto const reason = GENERATE(
        staleness_reason::disconnected, staleness_reason::credentials_expired);
    mirror_fixture f;
    auto const record{make_record("job-f", terminal, 4)};
    f.track(record, confirmation_state::confirmed);
    f.mirror.mark_all_unconfirmed(reason);

    f.clock.advance(window * 10);
    auto const got{f.get("job-f")};
    REQUIRE(got.has_value());
    REQUIRE(got->status == terminal);
    REQUIRE(got->error == record.record.error);
    // The status view shows that the entry is not confirmed. The status is
    // final, thus the confidence is not unknown.
    require_confidence(f, "job-f", status_confidence::possibly_stale, reason);
    REQUIRE(f.jobs.get_record_calls() == 0);
}

TEST_CASE("staleness: confirm_all makes each entry confirmed", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-1", job_status::queued),
        confirmation_state::confirmed);
    f.track(
        make_record("job-2", job_status::running, 3),
        confirmation_state::unconfirmed);
    f.mirror.mark_all_unconfirmed(staleness_reason::disconnected);
    f.clock.advance(window);
    REQUIRE_THROWS_AS(f.get("job-1"), aws_status_stale_error);
    REQUIRE_THROWS_AS(f.get("job-2"), aws_status_stale_error);

    f.mirror.confirm_all();
    require_status(f, "job-1", job_status::queued);
    require_status(f, "job-2", job_status::running);
    require_confidence(
        f, "job-1", status_confidence::confirmed, staleness_reason::none);
    require_confidence(
        f, "job-2", status_confidence::confirmed, staleness_reason::none);

    // A new mark starts a new window from the current time.
    f.mirror.mark_all_unconfirmed(staleness_reason::resynchronizing);
    f.clock.advance(window - std::chrono::milliseconds{1});
    require_status(f, "job-1", job_status::queued);
    f.clock.advance(std::chrono::milliseconds{1});
    REQUIRE_THROWS_AS(f.get("job-1"), aws_status_stale_error);
}

TEST_CASE("staleness: an unconfirmed track has the reason restarted", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-n", job_status::running, 2),
        confirmation_state::unconfirmed);
    require_confidence(
        f,
        "job-n",
        status_confidence::possibly_stale,
        staleness_reason::restarted);

    f.clock.advance(window);
    REQUIRE_THROWS_AS(f.get("job-n"), aws_status_stale_error);
    require_confidence(
        f, "job-n", status_confidence::unknown, staleness_reason::restarted);
}

TEST_CASE("staleness: tracked_non_terminal lists only the live jobs", tag)
{
    mirror_fixture f;
    f.track(
        make_record("job-q", job_status::queued),
        confirmation_state::confirmed);
    f.track(
        make_record("job-r", job_status::running, 2),
        confirmation_state::unconfirmed);
    f.track(
        make_record("job-s", job_status::succeeded, 3),
        confirmation_state::confirmed);
    f.track(
        make_record("job-f", job_status::failed, 3),
        confirmation_state::confirmed);
    f.track(
        make_record("job-c", job_status::cancelled, 2),
        confirmation_state::unconfirmed);

    auto sorted = [](std::vector<job_id> ids) {
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    REQUIRE(
        sorted(f.mirror.tracked_non_terminal())
        == std::vector<job_id>{"job-q", "job-r"});

    // A stale entry is still live.
    f.mirror.mark_all_unconfirmed(staleness_reason::disconnected);
    f.clock.advance(window);
    REQUIRE(
        sorted(f.mirror.tracked_non_terminal())
        == std::vector<job_id>{"job-q", "job-r"});

    // A terminal record removes the job from the list.
    REQUIRE(
        f.apply(make_record("job-q", job_status::succeeded, 2))
        == apply_outcome::applied);
    REQUIRE(f.mirror.tracked_non_terminal() == std::vector<job_id>{"job-r"});

    // An untracked job is not in the list.
    f.mirror.untrack("job-r");
    REQUIRE(f.mirror.tracked_non_terminal().empty());
}

TEST_CASE("local status mirror: put throws a logic error", tag)
{
    mirror_fixture f;
    auto const record{make_record("job-p", job_status::running)};

    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(f.mirror.put(
            job_record_key("job-p"), serialize_job_record(record.record))),
        std::logic_error);
    // The put did not add an entry.
    REQUIRE_FALSE(f.exists("job-p"));
    REQUIRE(f.mirror.name() == "mirror");
}

TEST_CASE("local status mirror: registration uses the clock seam", tag)
{
    // The clock must outlive the resources, which own the pool.
    test_clock clock;
    std::chrono::seconds const pool_window{30};
    fake_aws_pool_options const options;
    auto config{make_fake_aws_pool_config(options)};
    config[aws_pool_config_keys::STALENESS_WINDOW_S]
        = static_cast<std::size_t>(pool_window.count());
    inner_resources resources{service_config{config}};

    cas_intf* cas{nullptr};
    ac_intf* ac{nullptr};
    fake_job_store* jobs{nullptr};
    fake_dispatch* dispatch{nullptr};
    auto factories{make_fake_aws_pool_factories(
        resources, clock, std::chrono::hours{1}, &cas, &ac, &jobs, &dispatch)};
    int clock_calls{0};
    factories.make_clock = [&] {
        ++clock_calls;
        return make_test_clock_ref(clock);
    };
    register_aws_pool_from_config(resources, std::move(factories));
    REQUIRE(clock_calls == 1);

    pool_intf& pool{resources.pool(options.pool_name)};
    auto& mirror{dynamic_cast<local_status_mirror&>(pool.mutable_store())};
    auto const& view{dynamic_cast<pool_job_status_view_intf const&>(pool)};
    auto* const sync{find_aws_status_sync(pool)};
    REQUIRE(sync != nullptr);
    // Submit only after the first catch-up of the sync component.
    REQUIRE(wait_for_sync_state(*sync, sync_state::live));
    fake_status_channel& channel{jobs->hub()->channel_for(options.client_id)};

    // Submit a real job with a blob input and an int input. The start delay
    // keeps the job queued.
    seri_catalog cat{resources.get_seri_registry()};
    auto job{make_concat_job(
        cat,
        pool,
        "aws_mirror_clock/concat",
        make_blob(std::string(32, 'm')),
        21,
        options.input_size_boundary)};
    job_id const id{cppcoro::sync_wait(pool.submit(job.spec))};
    auto const queued{view.find_job_status(job.key)};
    REQUIRE(queued.has_value());
    REQUIRE(queued->id == id);
    REQUIRE(queued->status == job_status::queued);
    REQUIRE(queued->confidence == status_confidence::confirmed);

    // The window comes from the config, and the time comes from the clock
    // of make_clock. The steady clock would not move 30 s in this test. A
    // disconnect of the channel makes the sync component mark the entries
    // unconfirmed. While the channel is disconnected, no receive confirms
    // them again.
    channel.disconnect();
    REQUIRE(wait_for_condition(
        [&] { return sync->state() == sync_state::disconnected; }));
    clock.advance(pool_window - std::chrono::milliseconds{1});
    auto const inside{view.find_job_status(job.key)};
    REQUIRE(inside.has_value());
    REQUIRE(inside->confidence == status_confidence::possibly_stale);
    REQUIRE(inside->reason == staleness_reason::disconnected);
    REQUIRE(cppcoro::sync_wait(mirror.get(job_record_key(id))).has_value());

    clock.advance(std::chrono::milliseconds{1});
    auto const after{view.find_job_status(job.key)};
    REQUIRE(after.has_value());
    REQUIRE(after->confidence == status_confidence::unknown);
    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(mirror.get(job_record_key(id))),
        aws_status_stale_error);

    cppcoro::sync_wait(sync->shutdown());
    REQUIRE(sync->state() == sync_state::stopped);
    dispatch->stop();
}

// Durable state

namespace {

// A mirror that persists through a tracked_job_store on a fault injector,
// on a durable store that the test owns. A restart makes a new fixture on
// the same durable store.
struct durable_mirror_fixture
{
    explicit durable_mirror_fixture(mutable_store_intf& durable)
        : faults{"faults", durable}
    {
    }

    test_clock clock;
    test_clock_ref clock_ref{clock};
    fake_job_store jobs{"mirror_jobs"};
    fault_injecting_mutable_store faults;
    tracked_job_store persistence{faults, "mirror_pool"};
    local_status_mirror mirror{"mirror", persistence, jobs, window, clock_ref};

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

    void
    track(versioned_job_record seed, confirmation_state confirmation)
    {
        cppcoro::sync_wait(mirror.track(std::move(seed), confirmation));
    }

    apply_outcome
    apply(versioned_job_record next)
    {
        return cppcoro::sync_wait(mirror.apply(std::move(next)));
    }

    loaded_state
    load()
    {
        return cppcoro::sync_wait(mirror.load());
    }

    std::optional<pool_job_status>
    status(job_id const& id) const
    {
        return mirror.find_job_status("leaf/" + id);
    }

    // Requires that the status view of id has the given confidence and
    // reason.
    void
    require_confidence(
        job_id const& id,
        status_confidence confidence,
        staleness_reason reason) const
    {
        auto const value{status(id)};
        REQUIRE(value.has_value());
        REQUIRE(value->confidence == confidence);
        REQUIRE(value->reason == reason);
    }
};

// Returns the ids of the jobs that a new store on durable lists.
std::vector<job_id>
persisted_ids(mutable_store_intf& durable)
{
    tracked_job_store fresh{durable, "mirror_pool"};
    cppcoro::sync_wait(fresh.load());
    std::vector<job_id> ids;
    for (auto const& job : fresh.tracked())
    {
        ids.push_back(job.id);
    }
    return ids;
}

} // namespace

TEST_CASE("mirror load: a non-terminal entry loads unconfirmed", tag)
{
    memory_mutable_store_impl durable{"durable"};
    {
        durable_mirror_fixture before{durable};
        before.track(
            make_record("job-q", job_status::queued),
            confirmation_state::confirmed);
        before.track(
            make_record("job-r", job_status::queued),
            confirmation_state::confirmed);
        REQUIRE(
            before.apply(make_record("job-r", job_status::running, 2))
            == apply_outcome::applied);
        before.track(
            make_record("job-s", job_status::succeeded, 3),
            confirmation_state::confirmed);
        before.track(
            make_record("job-f", job_status::failed, 3, 2),
            confirmation_state::unconfirmed);
    }

    durable_mirror_fixture after{durable};
    // The constructor reads no persisted state.
    REQUIRE_FALSE(after.status("job-q").has_value());
    auto const state{after.load()};
    REQUIRE(state.entries.size() == 4);
    REQUIRE(state.unreadable.empty());

    // A non-terminal entry is unconfirmed with the reason restarted, also
    // when it was confirmed before the restart.
    for (auto const& [id, status] :
         {std::pair{job_id{"job-q"}, job_status::queued},
          std::pair{job_id{"job-r"}, job_status::running}})
    {
        INFO("job " << id);
        after.require_confidence(
            id,
            status_confidence::possibly_stale,
            staleness_reason::restarted);
        auto const record{after.get(id)};
        REQUIRE(record.has_value());
        REQUIRE(record->status == status);
    }
    REQUIRE(after.status("job-r")->attempt == 1);

    // A terminal entry is valid: confirmed, and get() gives it.
    after.require_confidence(
        "job-s", status_confidence::confirmed, staleness_reason::none);
    after.require_confidence(
        "job-f", status_confidence::confirmed, staleness_reason::none);
    REQUIRE(after.get("job-s")->status == job_status::succeeded);
    auto const failed{after.get("job-f")};
    REQUIRE(failed.has_value());
    REQUIRE(failed->status == job_status::failed);
    REQUIRE(failed->error == "provider error of job-f");
    REQUIRE(after.status("job-f")->attempt == 2);

    // After the window, a non-terminal entry is stale, but a terminal entry
    // stays readable.
    after.clock.advance(window);
    REQUIRE_THROWS_AS(after.get("job-q"), aws_status_stale_error);
    after.require_confidence(
        "job-q", status_confidence::unknown, staleness_reason::restarted);
    REQUIRE(after.get("job-s")->status == job_status::succeeded);
    REQUIRE(after.mirror.tracked_non_terminal().size() == std::size_t{2});
    REQUIRE(after.jobs.get_record_calls() == 0);
}

TEST_CASE("mirror load: an apply after a restart persists the change", tag)
{
    memory_mutable_store_impl durable{"durable"};
    {
        durable_mirror_fixture first{durable};
        first.track(
            make_record("job-a", job_status::queued),
            confirmation_state::confirmed);
    }
    {
        durable_mirror_fixture second{durable};
        second.load();
        REQUIRE(
            second.apply(make_record("job-a", job_status::running, 3))
            == apply_outcome::applied);
        second.require_confidence(
            "job-a", status_confidence::confirmed, staleness_reason::none);
        REQUIRE(
            second.faults.put_keys()
            == std::vector<std::string>{
                tracked_job_entry_key("mirror_pool", "job-a")});
    }
    durable_mirror_fixture third{durable};
    third.load();
    auto const status{third.status("job-a")};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::running);
    // The applied version came back: version 3 is not later than itself.
    REQUIRE(
        third.apply(make_record("job-a", job_status::succeeded, 3))
        == apply_outcome::discarded_not_later);
}

TEST_CASE("mirror load: an unreadable entry is not tracked", tag)
{
    memory_mutable_store_impl durable{"durable"};
    {
        durable_mirror_fixture before{durable};
        before.track(
            make_record("job-a", job_status::queued),
            confirmation_state::confirmed);
        before.track(
            make_record("job-b", job_status::queued),
            confirmation_state::confirmed);
        before.faults.tear_next_put(
            tracked_job_entry_key("mirror_pool", "job-a"));
        REQUIRE(
            before.apply(make_record("job-a", job_status::running, 2))
            == apply_outcome::applied);
    }

    durable_mirror_fixture after{durable};
    auto const state{after.load()};
    REQUIRE(state.entries.size() == 1);
    REQUIRE(state.entries[0].applied.record.id == "job-b");
    REQUIRE(state.unreadable.size() == 1);
    REQUIRE(state.unreadable[0].id == "job-a");

    // The torn entry gives no value from local state. A get() reads the job
    // store one time.
    REQUIRE_FALSE(after.status("job-a").has_value());
    REQUIRE_FALSE(
        cppcoro::sync_wait(after.mirror.exists(job_record_key("job-a"))));
    auto const run{make_record("job-a", job_status::running, 4)};
    REQUIRE(
        cppcoro::sync_wait(
            after.jobs.create_run(run.record.key, run, "client_a"))
            .outcome
        == create_run_outcome::created);
    auto const record{after.get("job-a")};
    REQUIRE(record.has_value());
    REQUIRE(record->status == job_status::running);
    REQUIRE(after.jobs.get_record_calls() == 1);
}

TEST_CASE(
    "mirror persistence: a failed write leaves the mirror unchanged", tag)
{
    memory_mutable_store_impl durable{"durable"};
    durable_mirror_fixture f{durable};
    auto const entry_key{tracked_job_entry_key("mirror_pool", "job-a")};

    SECTION("track")
    {
        f.faults.fail_next_put(entry_key, false);
        REQUIRE_THROWS_AS(
            f.track(
                make_record("job-a", job_status::queued),
                confirmation_state::confirmed),
            injected_put_error);
        REQUIRE_FALSE(f.status("job-a").has_value());
        REQUIRE_FALSE(
            cppcoro::sync_wait(f.mirror.exists(job_record_key("job-a"))));
        REQUIRE(persisted_ids(durable).empty());
    }
    SECTION("apply")
    {
        f.track(
            make_record("job-a", job_status::queued),
            confirmation_state::unconfirmed);
        f.faults.fail_next_put(entry_key, false);
        REQUIRE_THROWS_AS(
            f.apply(make_record("job-a", job_status::running, 2)),
            injected_put_error);
        auto const status{f.status("job-a")};
        REQUIRE(status.has_value());
        REQUIRE(status->status == job_status::queued);
        REQUIRE(status->confidence == status_confidence::possibly_stale);
        // The same record applies when the write succeeds.
        REQUIRE(
            f.apply(make_record("job-a", job_status::running, 2))
            == apply_outcome::applied);
        REQUIRE(f.status("job-a")->status == job_status::running);
    }
}

TEST_CASE("mirror persistence: forget removes the job from the list", tag)
{
    memory_mutable_store_impl durable{"durable"};
    durable_mirror_fixture f{durable};
    f.track(
        make_record("job-a", job_status::queued),
        confirmation_state::confirmed);
    f.track(
        make_record("job-b", job_status::queued),
        confirmation_state::confirmed);
    REQUIRE(persisted_ids(durable) == std::vector<job_id>{"job-a", "job-b"});

    // untrack() changes only the memory state.
    f.mirror.untrack("job-a");
    REQUIRE_FALSE(f.status("job-a").has_value());
    REQUIRE(persisted_ids(durable) == std::vector<job_id>{"job-a", "job-b"});

    // forget() also removes the job from the persisted list.
    cppcoro::sync_wait(f.mirror.forget("job-b"));
    REQUIRE_FALSE(f.status("job-b").has_value());
    REQUIRE(persisted_ids(durable) == std::vector<job_id>{"job-a"});

    // A forget() whose write fails still removes the memory entry.
    f.track(
        make_record("job-c", job_status::queued),
        confirmation_state::confirmed);
    f.faults.fail_next_put("aws_mirror/mirror_pool/index/*", false);
    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(f.mirror.forget("job-c")), injected_put_error);
    REQUIRE_FALSE(f.status("job-c").has_value());
    REQUIRE(persisted_ids(durable) == std::vector<job_id>{"job-a", "job-c"});
}
