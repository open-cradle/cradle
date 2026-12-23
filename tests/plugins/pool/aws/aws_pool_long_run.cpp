#include <chrono>
#include <future>
#include <string>
#include <thread>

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
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][long_run]";

// The simulated provider time of each job.
constexpr std::chrono::hours run_duration{12};

} // namespace

TEST_CASE("aws pool long run: a 12 h job ends succeeded with no error", tag)
{
    fake_aws_pool_env env;
    env.dispatch().set_run_duration(run_duration);
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_long_run/single",
        make_blob(std::string(32, 'h')),
        13,
        env.options().input_size_boundary)};

    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};
    REQUIRE(wait_for_condition(
        [&] { return env.dispatch().started_jobs() == 1; }));
    // The running status reaches the mirror through the channel.
    REQUIRE(env.wait_for_status_sync());

    // The observe loop has no deadline: it polls through the full run.
    non_caching_request_resolution_context ctx{env.resources()};
    auto observed{std::async(std::launch::async, [&] {
        return cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // Each simulated hour, the job is running, confirmed, at attempt 1.
    for (int hour = 1; hour < run_duration.count(); ++hour)
    {
        env.clock().advance(std::chrono::hours{1});
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
        INFO("hour " << hour);
        REQUIRE(
            observed.wait_for(std::chrono::seconds{0})
            == std::future_status::timeout);
        auto const status{env.status_view().find_job_status(job.key)};
        REQUIRE(status.has_value());
        REQUIRE(status->status == job_status::running);
        REQUIRE(status->attempt == 1);
        REQUIRE(status->confidence == status_confidence::confirmed);
    }

    // The last hour ends the run.
    env.clock().advance(std::chrono::hours{1});
    REQUIRE(
        observed.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    job_record const record{observed.get()};
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(record.error.empty());

    // No requeue: one attempt, and the versions queued, running, and
    // succeeded only.
    auto const held{env.jobs().peek_record(id)};
    REQUIRE(held.has_value());
    REQUIRE(held->attempt == 1);
    REQUIRE(held->version == 3);
    REQUIRE_FALSE(held->wait_reason.has_value());
    REQUIRE_FALSE(held->failure_kind.has_value());
    REQUIRE(env.clock().now() >= run_duration);
    REQUIRE(env.jobs().get_record_calls() == 0);
}

TEST_CASE("aws pool long run: the mixed tree resolves with 12 h jobs", tag)
{
    fake_aws_pool_env env;
    env.dispatch().set_run_duration(run_duration);
    seri_catalog cat{env.resources().get_seri_registry()};
    mixed_tree_inputs const in;
    auto tree{
        make_mixed_tree(cat, "aws_long_run", env.options().pool_name, in)};
    non_caching_request_resolution_context ctx{env.resources()};

    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The clock moves one hour each step. The bound on the steps stops a
    // test that fails.
    int steps{0};
    while (resolved.wait_for(std::chrono::milliseconds{20})
               != std::future_status::ready
           && steps < 200)
    {
        env.clock().advance(std::chrono::hours{1});
        ++steps;
    }
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE(resolved.get() == expected_mixed_tree_result(in));
    REQUIRE(env.clock().now() >= run_duration);

    // Each job ended succeeded at attempt 1, with no requeue.
    for (auto const& key : {tree.second.concat, tree.second.describe})
    {
        auto const id{env.jobs().peek_id(key)};
        REQUIRE(id.has_value());
        auto const held{env.jobs().peek_record(*id)};
        REQUIRE(held.has_value());
        REQUIRE(held->record.status == job_status::succeeded);
        REQUIRE(held->attempt == 1);
        REQUIRE(held->version == 3);
    }
    REQUIRE(env.jobs().get_record_calls() == 0);
}
