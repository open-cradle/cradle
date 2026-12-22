#include <chrono>
#include <cstddef>
#include <future>
#include <optional>
#include <string>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/core/get_unique_string.h>
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/resolve_pool.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/status_sync.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "mixed_tree.h"

using namespace cradle;

// Restart of the client process with the AWS pool on fakes. Each test
// destroys a pool and builds a new one through the registration, on the
// same durable store and the same fake AWS side (fake_aws_backend). No
// test waits on the real time.

namespace {

char const tag[] = "[plugins][pool][aws][restart]";

// A start delay that the test ends with a move of the clock.
constexpr std::chrono::hours held_start_delay{1};

// Returns options on backend and durable, with the given start delay.
fake_aws_pool_options
restart_options(
    fake_aws_backend& backend,
    memory_mutable_store_impl& durable,
    std::chrono::milliseconds start_delay)
{
    fake_aws_pool_options options;
    options.backend = &backend;
    options.mirror_durable = &durable;
    options.start_delay = start_delay;
    return options;
}

// Registers the concat provider in cat under uuid, and returns the pooled
// request of one concat leaf for pool_name.
auto
make_concat_request(
    seri_catalog& cat,
    std::string const& pool_name,
    std::string const& uuid,
    blob large,
    int small_value)
{
    auto req{rq_function(
        mixed_tree_props{request_uuid{uuid}},
        mixed_tree_concat,
        std::move(large),
        small_value)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{pool_name});
    return req;
}

// Returns the result text of the concat provider.
std::string
expected_concat(std::string const& large, int small_value)
{
    return "concat[" + large + "]:" + std::to_string(small_value);
}

} // namespace

TEST_CASE(
    "restart during a job: a job that ended while offline gives no new "
    "submit",
    tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable{"durable"};
    auto const options{restart_options(backend, durable, held_start_delay)};
    std::string const large(32, 'f');
    int const small_value{23};
    std::string const uuid{"aws_restart/finished"};
    job_id id;
    request_key key;
    {
        fake_aws_pool_env env{options};
        seri_catalog cat{env.resources().get_seri_registry()};
        auto job{make_concat_job(
            cat,
            env.pool(),
            uuid,
            make_blob(large),
            small_value,
            env.options().input_size_boundary)};
        id = cppcoro::sync_wait(env.pool().submit(job.spec));
        key = job.key;

        // The client process stops during the job. The job then ends on
        // the AWS side.
        env.stop_sync();
        env.clock().advance(held_start_delay);
        env.dispatch().wait_until_idle();
        REQUIRE(env.dispatch().finished_jobs() == 1);
    }
    auto const result_digest{cppcoro::sync_wait(backend.ac().get(key))};
    REQUIRE(result_digest.has_value());
    auto& channel{backend.hub()->channel_for(options.client_id)};

    std::size_t expected_snapshots{0};
    SECTION("the channel holds the changes")
    {
        REQUIRE(channel.pending() >= 2);
        expected_snapshots = 0;
    }
    SECTION("the record expired, and the channel lost the changes")
    {
        REQUIRE(backend.jobs().expire_record(id));
        channel.recreate();
        expected_snapshots = 1;
    }

    // A new client process. Its catch-up gives the end of the job: from
    // the held messages, or from the action cache after the snapshot.
    auto const reads{backend.jobs().get_records_calls()};
    auto const creates{backend.jobs().create_run_calls()};
    fake_aws_pool_env env{options};
    REQUIRE(backend.jobs().get_records_calls() == reads + expected_snapshots);
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->id == id);
    REQUIRE(status->status == job_status::succeeded);
    REQUIRE(status->confidence == status_confidence::confirmed);
    non_caching_request_resolution_context ctx{env.resources()};
    job_record const record{
        cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))};
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(record.output_digest == *result_digest);

    // The resolve of the same request is an action cache hit. It makes no
    // new run, and sends no job.
    seri_catalog cat{env.resources().get_seri_registry()};
    auto req{make_concat_request(
        cat, options.pool_name, uuid, make_blob(large), small_value)};
    REQUIRE(get_unique_string(*req.get_captured_id()) == key);
    blob const result{cppcoro::sync_wait(resolve_request(ctx, req))};
    REQUIRE(to_string(result) == expected_concat(large, small_value));
    REQUIRE(backend.jobs().create_run_calls() == creates);
    REQUIRE(env.dispatch().dispatch_calls() == 0);
    REQUIRE(backend.jobs().get_record_calls() == 0);
    env.stop_sync();
}

TEST_CASE(
    "restart during a job: a running job gives an attach and no second "
    "execution",
    tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable{"durable"};
    reset_mixed_tree_counts();
    // The fake dispatch of the client only takes the job into the queue. Its
    // start delay never ends in this test. A separate worker environment
    // plays the AWS worker, which goes on while the client restarts.
    constexpr std::chrono::hours never{1000};
    constexpr std::chrono::hours run_duration{2};
    auto const options{restart_options(backend, durable, never)};
    fake_aws_pool_options worker_options;
    worker_options.backend = &backend;
    worker_options.client_id = "aws_worker";
    fake_aws_pool_env worker{worker_options};
    worker.dispatch().set_run_duration(run_duration);
    seri_catalog worker_cat{worker.resources().get_seri_registry()};
    std::string const large(32, 'r');
    int const small_value{-17};
    std::string const uuid{"aws_restart/running"};
    auto const worker_job{make_concat_job(
        worker_cat,
        worker.pool(),
        uuid,
        make_blob(large),
        small_value,
        worker.options().input_size_boundary)};

    job_id id;
    {
        fake_aws_pool_env env{options};
        seri_catalog cat{env.resources().get_seri_registry()};
        auto job{make_concat_job(
            cat,
            env.pool(),
            uuid,
            make_blob(large),
            small_value,
            env.options().input_size_boundary)};
        REQUIRE(job.key == worker_job.key);
        id = cppcoro::sync_wait(env.pool().submit(job.spec));
        REQUIRE(env.dispatch().dispatch_calls() == 1);

        // The worker takes the job. The client sees running, and then its
        // process stops during the job.
        cppcoro::sync_wait(worker.dispatch().dispatch(id, worker_job.spec));
        REQUIRE(wait_for_condition(
            [&] { return worker.dispatch().started_jobs() == 1; }));
        REQUIRE(env.wait_for_status_sync());
        auto const status{env.status_view().find_job_status(job.key)};
        REQUIRE(status.has_value());
        REQUIRE(status->status == job_status::running);
        env.stop_sync();
    }
    auto& jobs{backend.jobs()};
    REQUIRE(jobs.peek_record(id)->record.status == job_status::running);

    // A new client process resolves the same request. The action cache has
    // no result yet. Thus, the submit attaches to the running job.
    fake_aws_pool_env env{options};
    auto const status{env.status_view().find_job_status(worker_job.key)};
    REQUIRE(status.has_value());
    REQUIRE(status->id == id);
    REQUIRE(status->status == job_status::running);
    auto const registrations{jobs.register_tracker_calls()};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto req{make_concat_request(
        cat, options.pool_name, uuid, make_blob(large), small_value)};
    REQUIRE(get_unique_string(*req.get_captured_id()) == worker_job.key);
    non_caching_request_resolution_context ctx{env.resources()};
    auto resolved{std::async(std::launch::async, [&] {
        return to_string(cppcoro::sync_wait(resolve_request(ctx, req)));
    })};
    release_jobs_on_exit const release{worker.dispatch(), backend.clock()};
    REQUIRE(wait_for_condition(
        [&] { return jobs.register_tracker_calls() == registrations + 1; }));

    // The worker ends the job. The resolve gives its result.
    backend.clock().advance(run_duration);
    REQUIRE(
        resolved.wait_for(std::chrono::seconds{10})
        == std::future_status::ready);
    REQUIRE(resolved.get() == expected_concat(large, small_value));

    // One run, one dispatch, and one execution of the provider.
    REQUIRE(jobs.peek_id(worker_job.key) == std::optional<job_id>{id});
    REQUIRE(jobs.record_count() == 1);
    REQUIRE(jobs.create_run_calls() == 2);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(jobs.trackers(id).contains(options.client_id));
    REQUIRE(env.dispatch().dispatch_calls() == 0);
    REQUIRE(worker.dispatch().finished_jobs() == 1);
    REQUIRE(mixed_tree_concat_runs == 1);
    auto const held{jobs.peek_record(id)};
    REQUIRE(held.has_value());
    REQUIRE(held->record.status == job_status::succeeded);
    REQUIRE(held->version == 3);
    REQUIRE(held->attempt == 1);
    env.stop_sync();
}

TEST_CASE(
    "remote conventions: a key and a digest that the AWS side writes resolve "
    "through the contracts",
    tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable{"durable"};
    auto const options{
        restart_options(backend, durable, std::chrono::milliseconds{0})};

    // Two requests with inputs of different types and sizes: a large blob
    // that goes by digest with a positive int, and a small blob that goes
    // inline with a negative int.
    struct case_values
    {
        std::string uuid;
        std::string large;
        int small_value;
    };
    std::vector<case_values> const cases{
        {"aws_conventions/large", std::string(40, 'g'), 7},
        {"aws_conventions/small", std::string(4, 'h'), -9}};
    REQUIRE(cases[0].large.size() > options.input_size_boundary);
    REQUIRE(cases[1].large.size() < options.input_size_boundary);

    std::vector<request_key> keys;
    {
        fake_aws_pool_env env{options};
        non_caching_request_resolution_context ctx{env.resources()};
        seri_catalog cat{env.resources().get_seri_registry()};
        for (auto const& c : cases)
        {
            INFO("request " << c.uuid);
            auto req{make_concat_request(
                cat,
                options.pool_name,
                c.uuid,
                make_blob(c.large),
                c.small_value)};
            blob const result{cppcoro::sync_wait(resolve_request(ctx, req))};
            REQUIRE(
                to_string(result) == expected_concat(c.large, c.small_value));
            request_key const key{get_unique_string(*req.get_captured_id())};
            keys.push_back(key);

            // The AWS side wrote the association under the request key,
            // and the content under its digest. The job record names the
            // same digest.
            auto const assoc{cppcoro::sync_wait(env.pool().ac().get(key))};
            REQUIRE(assoc.has_value());
            auto const content{
                cppcoro::sync_wait(env.pool().cas().get(*assoc))};
            REQUIRE(content.has_value());
            REQUIRE(digest_of(*content) == *assoc);
            REQUIRE(
                to_string(deserialize_value<blob>(*content))
                == expected_concat(c.large, c.small_value));
            auto const id{backend.jobs().peek_id(key)};
            REQUIRE(id.has_value());
            auto const held{backend.jobs().peek_record(*id)};
            REQUIRE(held.has_value());
            REQUIRE(held->record.status == job_status::succeeded);
            REQUIRE(held->record.output_digest == *assoc);
        }
        REQUIRE(env.dispatch().dispatch_calls() == cases.size());
    }

    // A new session on the same AWS side. Each completed job is an action
    // cache hit: no new run, and no job sent.
    auto const creates{backend.jobs().create_run_calls()};
    fake_aws_pool_env env{options};
    non_caching_request_resolution_context ctx{env.resources()};
    seri_catalog cat{env.resources().get_seri_registry()};
    for (std::size_t i = 0; i != cases.size(); ++i)
    {
        auto const& c{cases[i]};
        INFO("request " << c.uuid);
        auto req{make_concat_request(
            cat,
            options.pool_name,
            c.uuid,
            make_blob(c.large),
            c.small_value)};
        REQUIRE(get_unique_string(*req.get_captured_id()) == keys[i]);
        blob const result{cppcoro::sync_wait(resolve_request(ctx, req))};
        REQUIRE(to_string(result) == expected_concat(c.large, c.small_value));
    }
    REQUIRE(backend.jobs().create_run_calls() == creates);
    REQUIRE(env.dispatch().dispatch_calls() == 0);
    env.stop_sync();
}

TEST_CASE(
    "client identity: the same id after a restart keeps the buffered path",
    tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable{"durable"};
    auto options{restart_options(backend, durable, held_start_delay)};
    job_id id;
    request_key key;
    {
        fake_aws_pool_env env{options};
        seri_catalog cat{env.resources().get_seri_registry()};
        auto job{make_concat_job(
            cat,
            env.pool(),
            "aws_restart/identity",
            make_blob(std::string(32, 'i')),
            12,
            env.options().input_size_boundary)};
        id = cppcoro::sync_wait(env.pool().submit(job.spec));
        key = job.key;
        REQUIRE(env.wait_for_status_sync());
    }

    // While the client process is down, the AWS side writes a requeue at
    // attempt 2. The channel of client_a holds it.
    auto requeue{backend.jobs().peek_record(id).value()};
    requeue.version = 2;
    requeue.attempt = 2;
    requeue.wait_reason = "retry";
    REQUIRE(cppcoro::sync_wait(backend.jobs().write_status(requeue)));
    auto const reads{backend.jobs().get_records_calls()};

    std::size_t expected_snapshots{0};
    std::string expected_channel;
    SECTION("the same client id")
    {
        expected_snapshots = 0;
        expected_channel = "fake-status-client_a";
    }
    SECTION("a new client id")
    {
        // The new id names a different channel, with a different
        // generation. Thus, the catch-up falls back to a snapshot.
        options.client_id = "client_b";
        expected_snapshots = 1;
        expected_channel = "fake-status-client_b";
    }

    fake_aws_pool_env env{options};
    REQUIRE(env.channel().channel_name() == expected_channel);
    REQUIRE(backend.jobs().get_records_calls() == reads + expected_snapshots);
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    REQUIRE(status->id == id);
    REQUIRE(status->status == job_status::queued);
    REQUIRE(status->attempt == 2);
    REQUIRE(status->wait_reason == std::optional<std::string>{"retry"});
    REQUIRE(status->confidence == status_confidence::confirmed);
    REQUIRE(backend.jobs().get_record_calls() == 0);
    env.stop_sync();
}
