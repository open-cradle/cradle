#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include "../../../support/inner_service.h"
#include <cradle/external/external_api_impl.h>
#include <cradle/external_api.h>
#include <cradle/external_job_status.h>
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/generic.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/resolve_pool.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/pool_registration.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "mixed_tree.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][bounded_requeue]";

// A start delay that the test ends only when it moves the clock. Thus, a
// job stays queued until the test releases it. After a requeue, the job
// waits for this delay again.
constexpr std::chrono::hours held_start_delay{1};

// The version, the status, the attempt, and the wait reason of one change.
using change_step = std::tuple<
    std::uint64_t,
    job_status,
    std::uint32_t,
    std::optional<std::string>>;

// The wait reason of a requeue.
std::optional<std::string> const retry{"retry"};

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
                change.version,
                change.record.status,
                change.attempt,
                change.wait_reason);
        }
    }
    return steps;
}

// Returns the options of one client on backend. Each run stays queued until
// the test moves the clock.
fake_aws_pool_options
client_options(fake_aws_backend& backend, std::string client_id)
{
    fake_aws_pool_options options;
    options.backend = &backend;
    options.client_id = std::move(client_id);
    options.start_delay = held_start_delay;
    return options;
}

// Returns options with a held start.
fake_aws_pool_options
held_options()
{
    fake_aws_pool_options options;
    options.start_delay = held_start_delay;
    return options;
}

// Builds the concat job of uuid for the pool of env. The job has a blob
// input above the input size boundary and an int input.
concat_job
make_job(
    fake_aws_pool_env& env,
    seri_catalog& cat,
    std::string const& uuid,
    int small_value)
{
    return make_concat_job(
        cat,
        env.pool(),
        uuid,
        make_blob(std::string(32, 'q')),
        small_value,
        env.options().input_size_boundary);
}

// Returns the result of the concat job of make_job.
std::string
expected_concat(int small_value)
{
    return fmt::format("concat[{}]:{}", std::string(32, 'q'), small_value);
}

// Waits until the status view of env shows key as queued at attempt.
// Returns false when this does not occur in the real-time limit.
bool
wait_for_queued_attempt(
    fake_aws_pool_env& env, request_key const& key, std::uint32_t attempt)
{
    return wait_for_condition([&] {
        auto const status{env.status_view().find_job_status(key)};
        return status && status->status == job_status::queued
               && status->attempt == attempt;
    });
}

// Reads the content of digest from the CAS of pool as a string.
std::string
read_result(pool_intf& pool, digest const& value)
{
    auto const content{cppcoro::sync_wait(pool.cas().get(value))};
    REQUIRE(content.has_value());
    return to_string(deserialize_value<blob>(*content));
}

// A pooled provider that always fails, for a provider error.
cppcoro::task<blob>
failing_leaf(context_intf&, int)
{
    throw std::runtime_error{"intentional provider failure"};
    co_return blob{};
}

// Resolves req, and returns the message of the async_error that the
// resolve throws. Fails when the resolve throws no async_error.
template<typename Request>
std::string
resolve_error(non_caching_request_resolution_context& ctx, Request const& req)
{
    try
    {
        cppcoro::sync_wait(resolve_request(ctx, req));
    }
    catch (async_error const& e)
    {
        return e.what();
    }
    FAIL("the resolve threw no async_error");
    return {};
}

std::string const service_pool_name{"aws_requeue_pool"};
std::size_t const service_boundary{16};

// Starts a real service whose JSON config selects the AWS pool, with a
// value for each necessary aws/* key.
external::api_service
start_aws_test_service()
{
    std::string const json_config{fmt::format(
        R"({{ "disk_cache/start_empty": true, )"
        R"("{}": "{}", "{}": "{}", "{}": {}, "{}": "eu-west-1", )"
        R"("{}": "fake-cas", "{}": "fake-ac", "{}": "fake-jobs", )"
        R"("{}": "fake-dispatch", "{}": "fake-status-", )"
        R"("{}": "client_a" }})",
        pool_config_keys::FACTORY,
        aws_pool_config_values::AWS_POOL,
        pool_config_keys::NAME,
        service_pool_name,
        pool_config_keys::INPUT_SIZE_BOUNDARY,
        service_boundary,
        aws_pool_config_keys::REGION,
        aws_pool_config_keys::CAS_RESOURCE,
        aws_pool_config_keys::AC_RESOURCE,
        aws_pool_config_keys::MUTABLE_RESOURCE,
        aws_pool_config_keys::DISPATCH_RESOURCE,
        aws_pool_config_keys::STATUS_QUEUE_PREFIX,
        aws_pool_config_keys::CLIENT_ID)};
    return external::start_service(json_config);
}

} // namespace

TEST_CASE("bounded requeue: queued at attempt 2 comes before running", tag)
{
    fake_aws_pool_env env{held_options()};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto const job{make_job(env, cat, "requeue/visible", 31)};
    env.dispatch().inject_worker_loss(job.key);

    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // A worker takes the job, and the worker is lost. The AWS side writes
    // a requeue. The job waits for a worker again.
    env.clock().advance(held_start_delay);
    REQUIRE(wait_for_queued_attempt(env, job.key, 2));
    auto const requeued{env.status_view().find_job_status(job.key)};
    REQUIRE(requeued.has_value());
    REQUIRE(requeued->id == id);
    REQUIRE(requeued->status == job_status::queued);
    REQUIRE(requeued->attempt == 2);
    REQUIRE(requeued->wait_reason == retry);
    REQUIRE(requeued->confidence == status_confidence::confirmed);
    REQUIRE(requeued->error.empty());
    REQUIRE(env.dispatch().started_jobs() == 1);
    REQUIRE(env.dispatch().provider_runs() == 0);

    // A second worker takes the job, and the run ends at attempt 2.
    env.clock().advance(held_start_delay);
    non_caching_request_resolution_context ctx{env.resources()};
    job_record const record{
        cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))};
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(
        read_result(env.pool(), record.output_digest) == expected_concat(31));
    REQUIRE(env.wait_for_status_sync());

    // The client got queued at attempt 2 after the first running, and
    // before the second running.
    std::vector<change_step> const expected{
        {1, job_status::queued, 1, std::nullopt},
        {2, job_status::running, 1, std::nullopt},
        {3, job_status::queued, 2, retry},
        {4, job_status::running, 2, std::nullopt},
        {5, job_status::succeeded, 2, std::nullopt}};
    REQUIRE(steps_of(env.channel().delivered_changes(), id) == expected);

    // The view keeps the attempt. The wait reason applies only to queued.
    auto const done{env.status_view().find_job_status(job.key)};
    REQUIRE(done.has_value());
    REQUIRE(done->status == job_status::succeeded);
    REQUIRE(done->attempt == 2);
    REQUIRE_FALSE(done->wait_reason.has_value());
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().provider_runs() == 1);
    REQUIRE(env.jobs().create_run_calls() == 1);
}

TEST_CASE("bounded requeue: each client of a shared run sees the attempt", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    fake_aws_pool_env c{client_options(backend, "client_c")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    seri_catalog cat_c{c.resources().get_seri_registry()};
    auto const job_a{make_job(a, cat_a, "requeue/shared", 32)};
    auto const job_b{make_job(b, cat_b, "requeue/shared", 32)};
    auto const job_c{make_job(c, cat_c, "requeue/shared", 32)};
    REQUIRE(job_a.key == job_b.key);
    REQUIRE(job_a.key == job_c.key);
    // Client a makes the run, thus the dispatch of a runs it.
    a.dispatch().inject_worker_loss(job_a.key);

    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    REQUIRE(cppcoro::sync_wait(c.pool().submit(job_c.spec)) == id);
    release_jobs_on_exit const release{a.dispatch(), backend.clock()};

    // The requeue reaches each client through its own channel.
    backend.clock().advance(held_start_delay);
    for (auto* env : {&a, &b, &c})
    {
        INFO("client " << env->options().client_id);
        REQUIRE(wait_for_queued_attempt(*env, job_a.key, 2));
        auto const status{env->status_view().find_job_status(job_a.key)};
        REQUIRE(status.has_value());
        REQUIRE(status->id == id);
        REQUIRE(status->attempt == 2);
        REQUIRE(status->wait_reason == retry);
    }

    // The run ends. Each client sees the same outcome at the same attempt.
    backend.clock().advance(held_start_delay);
    std::optional<digest> first_digest;
    for (auto* env : {&a, &b, &c})
    {
        INFO("client " << env->options().client_id);
        non_caching_request_resolution_context ctx{env->resources()};
        job_record const record{
            cppcoro::sync_wait(observe_until_terminal(ctx, env->pool(), id))};
        REQUIRE(record.status == job_status::succeeded);
        if (!first_digest)
        {
            first_digest = record.output_digest;
        }
        REQUIRE(record.output_digest == *first_digest);
        auto const status{env->status_view().find_job_status(job_a.key)};
        REQUIRE(status.has_value());
        REQUIRE(status->status == job_status::succeeded);
        REQUIRE(status->attempt == 2);
    }
    REQUIRE(read_result(b.pool(), *first_digest) == expected_concat(32));
    auto const held{backend.jobs().peek_record(id)};
    REQUIRE(held.has_value());
    REQUIRE(held->attempt == 2);
    REQUIRE(held->version == 5);
    REQUIRE(a.dispatch().dispatch_calls() == 1);
    REQUIRE(b.dispatch().dispatch_calls() == 0);
    REQUIRE(c.dispatch().dispatch_calls() == 0);
}

TEST_CASE("bounded requeue: both status reads give the wait reason", tag)
{
    // The clock must outlive the service, which owns the fake dispatch.
    test_clock clock;
    auto service{start_aws_test_service()};
    inner_resources& core{service.impl().get_service_core()};
    cas_intf* cas{nullptr};
    ac_intf* ac{nullptr};
    fake_job_store* jobs{nullptr};
    fake_dispatch* dispatch{nullptr};
    register_aws_pool_from_config(
        core,
        make_fake_aws_pool_factories(
            core, clock, held_start_delay, &cas, &ac, &jobs, &dispatch));
    pool_intf& pool{core.pool(service_pool_name)};
    auto* const sync{find_aws_status_sync(pool)};
    REQUIRE(sync != nullptr);
    REQUIRE(wait_for_sync_state(*sync, sync_state::live));
    auto const& view{dynamic_cast<pool_job_status_view_intf const&>(pool)};
    auto const api_status = [&](request_key const& key) {
        return external::get_pool_job_status(service, service_pool_name, key);
    };

    seri_catalog cat{core.get_seri_registry()};
    auto const job{make_concat_job(
        cat,
        pool,
        "requeue/status_reads",
        make_blob(std::string(32, 'w')),
        33,
        service_boundary)};
    dispatch->inject_worker_loss(job.key);
    cppcoro::sync_wait(pool.submit(job.spec));

    // Before the requeue: attempt 1 and no wait reason.
    auto const first{api_status(job.key)};
    REQUIRE(first.has_value());
    REQUIRE(first->state == external::api_job_state::queued);
    REQUIRE(first->attempt == 1);
    REQUIRE_FALSE(first->wait_reason.has_value());

    // While the job is queued after the requeue, both reads give the
    // attempt 2 and the wait reason "retry".
    clock.advance(held_start_delay);
    REQUIRE(wait_for_condition([&] {
        auto const status{api_status(job.key)};
        return status && status->attempt == 2;
    }));
    auto const requeued{api_status(job.key)};
    REQUIRE(requeued.has_value());
    REQUIRE(requeued->state == external::api_job_state::queued);
    REQUIRE(requeued->wait_reason == retry);
    REQUIRE(
        requeued->confidence == external::api_status_confidence::confirmed);
    REQUIRE(requeued->error.empty());
    auto const local{view.find_job_status(job.key)};
    REQUIRE(local.has_value());
    REQUIRE(local->status == job_status::queued);
    REQUIRE(local->attempt == 2);
    REQUIRE(local->wait_reason == retry);

    // After the run: the attempt stays 2, and no read gives a wait reason.
    clock.advance(held_start_delay);
    REQUIRE(wait_for_condition([&] {
        auto const status{api_status(job.key)};
        return status && status->state == external::api_job_state::succeeded;
    }));
    auto const done{api_status(job.key)};
    REQUIRE(done.has_value());
    REQUIRE(done->attempt == 2);
    REQUIRE_FALSE(done->wait_reason.has_value());
    auto const local_done{view.find_job_status(job.key)};
    REQUIRE(local_done.has_value());
    REQUIRE(local_done->attempt == 2);
    REQUIRE_FALSE(local_done->wait_reason.has_value());
    REQUIRE(jobs->get_record_calls() == 0);

    cppcoro::sync_wait(sync->shutdown());
    REQUIRE(sync->state() == sync_state::stopped);
    dispatch->stop();
}

TEST_CASE("bounded requeue: failed at the bound gives the reason", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    reset_mixed_tree_counts();
    auto req{rq_function(
        mixed_tree_props{request_uuid{"requeue/bound"}},
        mixed_tree_describe,
        std::string{"bound"},
        0.5,
        std::int64_t{9})};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};
    // The worker is lost on each attempt up to the bound.
    REQUIRE(
        env.jobs().attempt_bound() == fake_job_store::default_attempt_bound);
    env.dispatch().inject_worker_loss(key, 3);

    // The text that the AWS side writes, or no value for an empty text.
    std::optional<std::string> aws_text;
    SECTION("the AWS side gives the reason")
    {
        aws_text = "the worker was lost 3 times; the attempt bound is 3";
    }
    SECTION("the AWS side gives no text")
    {
        aws_text = "";
    }
    env.jobs().set_bound_error_text(aws_text);

    non_caching_request_resolution_context ctx{env.resources()};
    std::string const message{resolve_error(ctx, req)};

    auto const id{env.jobs().peek_id(key)};
    REQUIRE(id.has_value());
    // An empty text from the AWS side gets a text from the mirror. Both
    // texts state the reason.
    std::string const expected{
        aws_text->empty() ? fmt::format(
            "job {} failed: the attempt bound was reached after 3 attempts",
            *id)
                          : *aws_text};
    REQUIRE(message == expected);

    // The AWS side wrote failed at the bound, with the kind of failure.
    auto const held{env.jobs().peek_record(*id)};
    REQUIRE(held.has_value());
    REQUIRE(held->record.status == job_status::failed);
    REQUIRE(held->attempt == 3);
    REQUIRE(held->version == 7);
    REQUIRE(held->failure_kind == job_failure_kind::attempt_bound_reached);
    REQUIRE(held->record.error == *aws_text);
    REQUIRE(env.dispatch().provider_runs() == 0);
    REQUIRE(mixed_tree_describe_runs == 0);

    // The client saw each requeue, then failed at attempt 3.
    REQUIRE(env.wait_for_status_sync());
    std::vector<change_step> const steps{
        {1, job_status::queued, 1, std::nullopt},
        {2, job_status::running, 1, std::nullopt},
        {3, job_status::queued, 2, retry},
        {4, job_status::running, 2, std::nullopt},
        {5, job_status::queued, 3, retry},
        {6, job_status::running, 3, std::nullopt},
        {7, job_status::failed, 3, std::nullopt}};
    REQUIRE(steps_of(env.channel().delivered_changes(), *id) == steps);

    // The status view gives the same error text.
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::failed);
    REQUIRE(status->attempt == 3);
    REQUIRE(status->error == expected);
    REQUIRE_FALSE(status->wait_reason.has_value());
}

TEST_CASE("bounded requeue: a provider error gives no requeue", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"requeue/provider_error"}},
        failing_leaf,
        34)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};

    non_caching_request_resolution_context ctx{env.resources()};
    std::string const message{resolve_error(ctx, req)};
    REQUIRE_THAT(
        message, Catch::Matchers::Contains("intentional provider failure"));

    // One attempt only: queued, running, and failed with the kind
    // provider_error.
    auto const id{env.jobs().peek_id(key)};
    REQUIRE(id.has_value());
    auto const held{env.jobs().peek_record(*id)};
    REQUIRE(held.has_value());
    REQUIRE(held->record.status == job_status::failed);
    REQUIRE(held->attempt == 1);
    REQUIRE(held->version == 3);
    REQUIRE(held->failure_kind == job_failure_kind::provider_error);
    REQUIRE_FALSE(held->wait_reason.has_value());
    REQUIRE(env.wait_for_status_sync());
    std::vector<change_step> const steps{
        {1, job_status::queued, 1, std::nullopt},
        {2, job_status::running, 1, std::nullopt},
        {3, job_status::failed, 1, std::nullopt}};
    REQUIRE(steps_of(env.channel().delivered_changes(), *id) == steps);
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::failed);
    REQUIRE(status->attempt == 1);
    REQUIRE(status->error == message);
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().started_jobs() == 1);
}

TEST_CASE("bounded requeue: observation continues across a requeue", tag)
{
    fake_aws_pool_env env{held_options()};
    seri_catalog cat{env.resources().get_seri_registry()};
    reset_mixed_tree_counts();
    blob const large{make_blob(std::string(48, 'o'))};
    int const small_value{35};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"requeue/observe"}},
        mixed_tree_concat,
        large,
        small_value)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};
    env.dispatch().inject_worker_loss(key);

    non_caching_request_resolution_context ctx{env.resources()};
    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, req)));
    })};
    release_jobs_on_exit const release{env.dispatch(), env.clock()};

    // The resolve submits the job. Then the worker is lost, and the job is
    // queued again. The resolve does not end.
    REQUIRE(wait_for_condition(
        [&] { return env.dispatch().dispatch_calls() == 1; }));
    env.clock().advance(held_start_delay);
    REQUIRE(wait_for_queued_attempt(env, key, 2));
    REQUIRE(
        resolved.wait_for(std::chrono::milliseconds{50})
        == std::future_status::timeout);

    // The second attempt ends the run, and the resolve gives its result.
    env.clock().advance(held_start_delay);
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE(
        resolved.get()
        == fmt::format("concat[{}]:{}", to_string(large), small_value));
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().provider_runs() == 1);
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(env.jobs().create_run_calls() == 1);
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::succeeded);
    REQUIRE(status->attempt == 2);
}

TEST_CASE("bounded requeue: a submit after failed starts a new run", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"requeue/new_run"}},
        mixed_tree_concat,
        make_blob(std::string(32, 'n')),
        36)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};
    // A lower bound: the second loss gives failed.
    env.jobs().set_attempt_bound(2);
    env.dispatch().inject_worker_loss(key, 2);
    non_caching_request_resolution_context ctx{env.resources()};

    std::string const message{resolve_error(ctx, req)};
    auto const failed_id{env.jobs().peek_id(key)};
    REQUIRE(failed_id.has_value());
    REQUIRE_THAT(message, Catch::Matchers::Contains("the attempt bound is 2"));
    auto const failed{env.jobs().peek_record(*failed_id)};
    REQUIRE(failed.has_value());
    REQUIRE(failed->record.status == job_status::failed);
    REQUIRE(failed->attempt == 2);
    REQUIRE(failed->failure_kind == job_failure_kind::attempt_bound_reached);

    // A later resolve of the same request starts a new run with a new id.
    std::string const result{
        to_string(cppcoro::sync_wait(resolve_request(ctx, req)))};
    REQUIRE(result == fmt::format("concat[{}]:36", std::string(32, 'n')));
    auto const new_id{env.jobs().peek_id(key)};
    REQUIRE(new_id.has_value());
    REQUIRE(*new_id != *failed_id);
    REQUIRE(env.dispatch().dispatch_calls() == 2);
    REQUIRE(env.jobs().replace_stale_run_calls() == 1);
    auto const fresh{env.jobs().peek_record(*new_id)};
    REQUIRE(fresh.has_value());
    REQUIRE(fresh->record.status == job_status::succeeded);
    REQUIRE(fresh->attempt == 1);
    REQUIRE(fresh->version == 3);
    // The failed run does not change.
    REQUIRE(
        env.jobs().peek_record(*failed_id)->record.status
        == job_status::failed);
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->id == *new_id);
    REQUIRE(status->status == job_status::succeeded);
    REQUIRE(status->attempt == 1);
}
