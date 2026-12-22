#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/status_sync.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "resync_fixture.h"

using namespace cradle;

// Credential expiry and the degraded state (detailed design sections 6.6
// and 6.10). Each test stops the sync component through shutdown(). No
// test waits on the real time.

namespace {

char const tag[] = "[plugins][pool][aws][status_sync][degraded]";

// The step of the clock in the tests of the retry count.
constexpr std::chrono::seconds idle_step{5};

// The length of the idle period in the tests of the retry count.
constexpr std::chrono::hours idle_period{1};

// Moves the clock until period passed, in steps of step or less. A step
// never goes past the next deadline of a clock waiter. When the clock
// reaches that deadline, the next step waits until the waiter handled it
// and waits again with a later deadline. Thus, the sync component does
// each retry that is due, with no wait on the real time. A wake-up before
// a deadline does not end the wait of the waiter.
void
advance_while_idle(
    test_clock& clock, std::chrono::seconds period, std::chrono::seconds step)
{
    auto const end{clock.now() + period};
    while (clock.now() < end)
    {
        auto const now{clock.now()};
        auto const next{clock.wait_for_deadline_after(now)};
        REQUIRE(next.has_value());
        auto const to_next{
            std::min<test_clock::duration>({*next - now, end - now, step})};
        clock.advance(to_next);
    }
}

} // namespace

TEST_CASE(
    "credential expiry: it is reported as expiry, not as a transport fault",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();

    SECTION("expired credentials put the component in degraded at once")
    {
        f.channel.expire_credentials();
        f.wait_for_state(sync_state::degraded);
        require_resync_status(
            f,
            "job-a",
            job_status::queued,
            status_confidence::possibly_stale,
            staleness_reason::credentials_expired);
    }
    SECTION("a transport fault puts the component in disconnected")
    {
        f.channel.disconnect();
        f.wait_for_state(sync_state::disconnected);
        require_resync_status(
            f,
            "job-a",
            job_status::queued,
            status_confidence::possibly_stale,
            staleness_reason::disconnected);
    }

    // The clock did not move. Inside the staleness window, the record
    // stays readable.
    REQUIRE(f.clock.now() == test_clock::duration{0});
    REQUIRE(f.get("job-a")->status == job_status::queued);
    f.stop();
}

TEST_CASE("credential expiry: the status view shows the reason at once", tag)
{
    fake_aws_pool_options options;
    options.start_delay = std::chrono::hours{1};
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_expiry/view",
        make_blob(std::string(32, 'x')),
        31,
        env.options().input_size_boundary)};
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};
    REQUIRE(env.wait_for_status_sync());

    // The credentials expire. The view of the pool shows the reason with
    // no move of the clock.
    env.channel().expire_credentials();
    REQUIRE(wait_for_sync_state(env.sync(), sync_state::degraded));
    auto const status{env.status_view().find_job_status(job.key)};
    REQUIRE(status.has_value());
    REQUIRE(status->id == id);
    REQUIRE(status->status == job_status::queued);
    REQUIRE(status->confidence == status_confidence::possibly_stale);
    REQUIRE(status->reason == staleness_reason::credentials_expired);
    REQUIRE(env.clock().now() == test_clock::duration{0});

    env.stop_sync();
    REQUIRE(env.sync().state() == sync_state::stopped);
}

TEST_CASE(
    "credential expiry: an error comes only after the staleness window", tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.start_job("job-done");
    f.write(make_resync_record("job-done", job_status::succeeded, 2));
    f.wait_idle();

    f.channel.expire_credentials();
    f.wait_for_state(sync_state::degraded);

    // Just before the end of the window, the record stays readable.
    f.clock.advance(resync_window - std::chrono::seconds{1});
    REQUIRE(f.get("job-a")->status == job_status::queued);
    require_resync_status(
        f,
        "job-a",
        job_status::queued,
        status_confidence::possibly_stale,
        staleness_reason::credentials_expired);

    // At the end of the window, a read of a non-terminal record throws
    // the credentials error, not the staleness error.
    f.clock.advance(std::chrono::seconds{1});
    REQUIRE_THROWS_AS(f.get("job-a"), aws_credentials_expired_error);
    require_resync_status(
        f,
        "job-a",
        job_status::queued,
        status_confidence::unknown,
        staleness_reason::credentials_expired);

    // A terminal record stays readable.
    REQUIRE(f.get("job-done")->status == job_status::succeeded);
    REQUIRE(f.sync->state() == sync_state::degraded);
    f.stop();
}

TEST_CASE("credential expiry: a catch-up runs after renewal", tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();

    f.channel.expire_credentials();
    f.wait_for_state(sync_state::degraded);
    f.clock.advance(resync_window);
    REQUIRE_THROWS_AS(f.get("job-a"), aws_credentials_expired_error);

    // A change during the expiry stays in the channel.
    f.write(make_resync_record("job-a", job_status::running, 2));
    REQUIRE(f.channel.pending() == 1);

    // The credentials are renewed. After the backoff, the next receive
    // succeeds, and the catch-up applies the held change.
    f.channel.reconnect();
    auto const reads{f.jobs.get_records_calls()};
    REQUIRE(advance_until_idle_receive(
        f.clock, f.channel, std::chrono::seconds{30}));
    REQUIRE(f.sync->state() == sync_state::live);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-a")->status == job_status::running);
    // The channel generation did not change, thus the catch-up used the
    // buffered path.
    REQUIRE(f.jobs.get_records_calls() == reads);
    f.stop();
}

TEST_CASE(
    "credential expiry: submit gives the credentials error to the caller", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_expiry/submit",
        make_blob(std::string(32, 'y')),
        -4,
        env.options().input_size_boundary)};

    SECTION("expired credentials of the job store")
    {
        env.jobs().set_fault(job_store_fault::credentials_expired);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(env.pool().submit(job.spec)),
            aws_credentials_expired_error);
    }
    SECTION("a transport fault of the job store")
    {
        env.jobs().set_fault(job_store_fault::transport);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(env.pool().submit(job.spec)),
            aws_transport_error);
    }

    // The submit made no run and sent no job.
    env.jobs().set_fault(std::nullopt);
    REQUIRE_FALSE(env.jobs().peek_id(job.key).has_value());
    REQUIRE(env.dispatch().dispatch_calls() == 0);
    REQUIRE_FALSE(env.status_view().find_job_status(job.key).has_value());
    env.stop_sync();
}

TEST_CASE(
    "aws-side outage: a disconnect longer than the window gives degraded, "
    "then catching_up and live",
    tag)
{
    resync_fixture f;
    f.start();
    f.start_job("job-a");
    f.wait_idle();

    f.channel.disconnect();
    f.wait_for_state(sync_state::disconnected);
    f.clock.advance(resync_window);
    f.wait_for_state(sync_state::degraded);
    REQUIRE_THROWS_AS(f.get("job-a"), aws_status_stale_error);
    require_resync_status(
        f,
        "job-a",
        job_status::queued,
        status_confidence::unknown,
        staleness_reason::disconnected);

    // During the outage, the AWS side makes the channel again, and writes
    // a change. Thus, the catch-up reads a snapshot. The hook of the
    // snapshot read records the state and the reason at that time.
    f.channel.recreate();
    f.write(make_resync_record("job-a", job_status::running, 2));
    std::atomic<sync_state> state_in_catch_up{sync_state::stopped};
    std::atomic<staleness_reason> reason_in_catch_up{staleness_reason::none};
    std::atomic<bool> hook_ran{false};
    f.hooked.after_next_get_records([&] {
        state_in_catch_up.store(f.sync->state());
        auto const view{f.status("job-a")};
        if (view)
        {
            reason_in_catch_up.store(view->reason);
        }
        hook_ran.store(true);
    });

    // A good receive starts the catch-up. Then the component is live.
    f.channel.reconnect();
    REQUIRE(advance_until_idle_receive(
        f.clock, f.channel, std::chrono::seconds{30}));
    REQUIRE(hook_ran.load());
    REQUIRE(state_in_catch_up.load() == sync_state::catching_up);
    REQUIRE(reason_in_catch_up.load() == staleness_reason::resynchronizing);
    REQUIRE(f.sync->state() == sync_state::live);
    require_resync_status(
        f,
        "job-a",
        job_status::running,
        status_confidence::confirmed,
        staleness_reason::none);
    REQUIRE(f.get("job-a")->status == job_status::running);
    f.stop();
}

TEST_CASE(
    "aws-side outage: the retry count in an idle degraded period is bounded",
    tag)
{
    resync_fixture f;
    auto const cap{f.settings.retry_backoff_cap};
    REQUIRE(cap == std::chrono::seconds{60});
    f.start();
    f.start_job("job-a");
    f.wait_idle();

    SECTION("a disconnect")
    {
        f.channel.disconnect();
        f.wait_for_state(sync_state::disconnected);
        advance_while_idle(f.clock, resync_window, idle_step);
    }
    SECTION("expired credentials")
    {
        f.channel.expire_credentials();
        f.wait_for_state(sync_state::degraded);
        advance_while_idle(f.clock, resync_window, idle_step);
    }
    f.wait_for_state(sync_state::degraded);

    // One idle hour in degraded, in steps of 5 s or less: 720 steps or
    // more. Each retry is one receive, and the backoff is at its cap.
    // Thus, the count is at most one receive for each cap period, plus
    // one.
    auto const before{f.channel.receive_calls()};
    advance_while_idle(
        f.clock,
        std::chrono::duration_cast<std::chrono::seconds>(idle_period),
        idle_step);
    auto const retries{f.channel.receive_calls() - before};
    auto const bound{static_cast<std::size_t>(idle_period / cap) + 1};
    INFO("receives in the idle period: " << retries);
    REQUIRE(retries <= bound);
    // The component still tries at the capped backoff: the count is near
    // the bound, and far below one receive for each step.
    REQUIRE(retries + 2 >= bound);
    REQUIRE(f.sync->state() == sync_state::degraded);
    f.stop();
}
