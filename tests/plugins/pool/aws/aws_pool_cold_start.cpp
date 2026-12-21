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

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][cold_start]";

// The simulated time until a worker is free.
constexpr std::chrono::hours cold_start_delay{2};

} // namespace

TEST_CASE("aws pool cold start: submit returns before a worker is free", tag)
{
    fake_aws_pool_options options;
    options.start_delay = cold_start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_cold_start/submit",
        make_blob(std::string(32, 'g')),
        12,
        env.options().input_size_boundary)};

    // No worker is free, and the clock does not move. submit returns, and
    // the job is queued.
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().started_jobs() == 0);
    auto const status{env.status_view().find_job_status(job.key)};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::queued);
    REQUIRE(status->attempt == 1);
    REQUIRE(env.jobs().peek_record(id)->version == 1);

    // When a worker becomes free, the job runs to succeeded.
    env.clock().advance(cold_start_delay);
    non_caching_request_resolution_context ctx{env.resources()};
    job_record const record{
        cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))};
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(env.jobs().get_record_calls() == 0);
}

TEST_CASE("aws pool cold start: the resolve tolerates a long queued wait", tag)
{
    fake_aws_pool_options options;
    options.start_delay = cold_start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    mixed_tree_inputs const in;
    auto tree{make_mixed_tree(cat, "aws_cold_start", options.pool_name, in)};
    non_caching_request_resolution_context ctx{env.resources()};

    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The first pooled leaf is submitted, and waits in the queue. The
    // observe loop polls for a real time with no error.
    REQUIRE(wait_for_condition(
        [&] { return env.dispatch().dispatch_calls() >= 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{0})
        == std::future_status::timeout);
    REQUIRE(env.dispatch().started_jobs() == 0);
    auto const first_key{env.dispatch().accepted_specs().at(0).key};
    auto const queued{env.status_view().find_job_status(first_key)};
    REQUIRE(queued.has_value());
    REQUIRE(queued->status == job_status::queued);

    // The clock moves in steps until each job has had a worker. The bound
    // on the steps stops a test that fails.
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
    REQUIRE(env.clock().now() >= cold_start_delay);
    REQUIRE(env.dispatch().finished_jobs() == 2);
    REQUIRE(env.jobs().get_record_calls() == 0);
}
