#include <chrono>
#include <future>
#include <string>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/resolve/resolve_pool.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/status_sync.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][outage][status_sync]";

// The time until a worker is free. The tests do not end it before the
// outage.
constexpr std::chrono::hours start_delay{1};

// The default staleness window of the AWS pool.
constexpr std::chrono::seconds window{300};

// Requires that the view of key has the given confidence and reason.
void
require_confidence(
    fake_aws_pool_env& env,
    request_key const& key,
    status_confidence confidence,
    staleness_reason reason)
{
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->confidence == confidence);
    REQUIRE(status->reason == reason);
}

} // namespace

TEST_CASE(
    "aws-side outage: the resolve continues over a short disconnect", tag)
{
    fake_aws_pool_options options;
    options.start_delay = start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    mixed_tree_inputs const in;
    auto tree{make_mixed_tree(cat, "aws_outage", options.pool_name, in)};
    non_caching_request_resolution_context ctx{env.resources()};

    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The first pooled leaf waits in the queue.
    REQUIRE(wait_for_condition(
        [&] { return env.dispatch().dispatch_calls() >= 1; }));
    REQUIRE(env.wait_for_status_sync());
    auto const first_key{env.dispatch().accepted_specs().at(0).key};
    require_confidence(
        env, first_key, status_confidence::confirmed, staleness_reason::none);

    // The channel disconnects for less than the staleness window. The
    // entries become possibly stale, and the observe loop continues to
    // poll with no error.
    env.channel().disconnect();
    REQUIRE(wait_for_condition(
        [&] { return env.sync().state() == sync_state::disconnected; }));
    env.clock().advance(std::chrono::seconds{60});
    require_confidence(
        env,
        first_key,
        status_confidence::possibly_stale,
        staleness_reason::disconnected);
    REQUIRE(
        resolved.wait_for(std::chrono::milliseconds{200})
        == std::future_status::timeout);
    REQUIRE(
        env.status_view().find_job_status(first_key)->status
        == job_status::queued);

    // The channel reconnects. After the backoff and one receive, the
    // entries are confirmed again.
    env.channel().reconnect();
    REQUIRE(advance_until_idle_receive(
        env.clock(), env.channel(), std::chrono::seconds{10}));
    auto const calls{env.channel().wait_for_idle_receive()};
    REQUIRE(calls != 0);
    env.clock().advance(std::chrono::seconds{20});
    REQUIRE(env.channel().wait_for_receive_calls(calls + 1));
    REQUIRE(env.sync().state() == sync_state::live);
    require_confidence(
        env, first_key, status_confidence::confirmed, staleness_reason::none);

    // The workers become free. The clock moves in steps until each job has
    // had a worker. The bound on the steps stops a test that fails.
    int steps{0};
    while (resolved.wait_for(std::chrono::milliseconds{20})
               != std::future_status::ready
           && steps < 400)
    {
        env.clock().advance(std::chrono::minutes{30});
        ++steps;
    }
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE(resolved.get() == expected_mixed_tree_result(in));
    REQUIRE(env.dispatch().finished_jobs() == 2);

    // The polls read only the mirror.
    REQUIRE(env.jobs().get_record_calls() == 0);
    env.stop_sync();
    REQUIRE(env.sync().state() == sync_state::stopped);
}

TEST_CASE("aws-side outage: a long disconnect gives the resolve an error", tag)
{
    fake_aws_pool_options options;
    options.start_delay = start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_outage/long",
        make_blob(std::string(32, 'l')),
        42,
        env.options().input_size_boundary)};
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};
    REQUIRE(env.wait_for_status_sync());

    non_caching_request_resolution_context ctx{env.resources()};
    auto observed{std::async(std::launch::async, [&] {
        return cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The channel disconnects for the staleness window. The mirror then
    // gives a backend error, and the observe loop ends with it.
    env.channel().disconnect();
    REQUIRE(wait_for_condition(
        [&] { return env.sync().state() == sync_state::disconnected; }));
    env.clock().advance(window);
    REQUIRE(
        observed.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE_THROWS_AS(observed.get(), aws_status_stale_error);
    require_confidence(
        env,
        job.key,
        status_confidence::unknown,
        staleness_reason::disconnected);
    REQUIRE(env.jobs().get_record_calls() == 0);

    env.stop_sync();
    REQUIRE(env.sync().state() == sync_state::stopped);
}
