#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <future>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include "../../../support/inner_service.h"
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/plugins/pool/aws/cas_checked_ac.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][spurious_requeue]";
char const stale_ac_tag[] = "[plugins][pool][aws][cas_checked_ac]";

// A start delay that the test ends only when it moves the clock. After a
// requeue, the job waits for this delay again.
constexpr std::chrono::hours held_start_delay{1};

// The version, the status, and the attempt of one change.
using change_step = std::tuple<std::uint64_t, job_status, std::uint32_t>;

// Returns the step of each change of job id, in order.
std::vector<change_step>
steps_of(std::vector<versioned_job_record> const& changes, job_id const& id)
{
    std::vector<change_step> steps;
    for (auto const& change : changes)
    {
        if (change.record.id == id)
        {
            steps.emplace_back(
                change.version, change.record.status, change.attempt);
        }
    }
    return steps;
}

} // namespace

TEST_CASE("spurious requeue: a duplicate delivery completes correctly", tag)
{
    fake_aws_pool_options options;
    options.start_delay = held_start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    reset_mixed_tree_counts();
    blob const large{make_blob(std::string(40, 'd'))};
    int const small_value{51};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"spurious/duplicate"}},
        mixed_tree_concat,
        large,
        small_value)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};
    std::string const expected{
        fmt::format("concat[{}]:{}", to_string(large), small_value)};
    env.dispatch().inject_duplicate_delivery(key);

    non_caching_request_resolution_context ctx{env.resources()};
    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, req)));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The provider runs one time. Then the duplicate message causes a
    // visible requeue that uses one attempt.
    REQUIRE(wait_for_condition(
        [&] { return env.dispatch().dispatch_calls() == 1; }));
    env.clock().advance(held_start_delay);
    REQUIRE(wait_for_condition([&] {
        auto const status{env.status_view().find_job_status(key)};
        return status && status->status == job_status::queued
               && status->attempt == 2;
    }));
    auto const requeued{env.status_view().find_job_status(key)};
    REQUIRE(requeued.has_value());
    REQUIRE(requeued->wait_reason == std::optional<std::string>{"retry"});
    REQUIRE(env.dispatch().provider_runs() == 1);
    REQUIRE(
        resolved.wait_for(std::chrono::milliseconds{50})
        == std::future_status::timeout);

    // The second worker finds the result, and the run ends.
    env.clock().advance(held_start_delay);
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE(resolved.get() == expected);

    // The provider ran one time only, and one terminal status occurred.
    REQUIRE(env.dispatch().provider_runs() == 1);
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().finished_jobs() == 1);
    auto const id{env.jobs().peek_id(key)};
    REQUIRE(id.has_value());
    REQUIRE(env.wait_for_status_sync());
    std::vector<change_step> const steps{
        {1, job_status::queued, 1},
        {2, job_status::running, 1},
        {3, job_status::queued, 2},
        {4, job_status::running, 2},
        {5, job_status::succeeded, 2}};
    REQUIRE(steps_of(env.channel().delivered_changes(), *id) == steps);
    auto const held{env.jobs().peek_record(*id)};
    REQUIRE(held.has_value());
    REQUIRE(held->record.status == job_status::succeeded);
    REQUIRE_FALSE(held->failure_kind.has_value());

    // The action cache has one association, to the correct content. A
    // later resolve gives the same result with no new job.
    auto const assoc{cppcoro::sync_wait(env.pool().ac().get(key))};
    REQUIRE(assoc == std::optional<digest>{held->record.output_digest});
    REQUIRE(
        to_string(cppcoro::sync_wait(resolve_request(ctx, req))) == expected);
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.jobs().create_run_calls() == 1);
    REQUIRE(mixed_tree_concat_runs == 1);
}

TEST_CASE(
    "cas_checked_ac: an action cache entry with no content gives a submit",
    stale_ac_tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    reset_mixed_tree_counts();
    std::string const label{"stale"};
    double const scale{1.25};
    std::int64_t const count{-7};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"cas_checked_ac/stale_entry"}},
        mixed_tree_describe,
        label,
        scale,
        count)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};

    // The remote action cache has an association to a digest whose content
    // is not in the remote CAS, as after an expiry of the content.
    digest const absent{digest_of(make_blob("expired content"))};
    cppcoro::sync_wait(env.ac().put(key, absent));
    REQUIRE_FALSE(cppcoro::sync_wait(env.cas().exists(absent)));
    REQUIRE(dynamic_cast<cas_checked_ac*>(&env.pool().ac()) != nullptr);
    REQUIRE_FALSE(cppcoro::sync_wait(env.pool().ac().get(key)).has_value());

    non_caching_request_resolution_context ctx{env.resources()};
    std::string const result{
        to_string(cppcoro::sync_wait(resolve_request(ctx, req)))};

    // The stale association was a miss. Thus, the resolve submitted a job,
    // and the provider ran.
    REQUIRE(result == fmt::format("describe[{}]:{}:{}", label, scale, count));
    REQUIRE(env.jobs().create_run_calls() == 1);
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().provider_runs() == 1);
    REQUIRE(mixed_tree_describe_runs == 1);

    // The new run stored its result in the CAS.
    auto const id{env.jobs().peek_id(key)};
    REQUIRE(id.has_value());
    auto const held{env.jobs().peek_record(*id)};
    REQUIRE(held.has_value());
    REQUIRE(held->record.status == job_status::succeeded);
    REQUIRE(held->record.output_digest != absent);
    REQUIRE(cppcoro::sync_wait(env.cas().exists(held->record.output_digest)));
}
