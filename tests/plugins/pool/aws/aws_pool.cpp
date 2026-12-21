#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <exception>
#include <future>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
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
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][aws_pool]";

// A start delay that the test never ends, thus the job stays queued.
constexpr std::chrono::hours held_start_delay{1};

} // namespace

TEST_CASE("aws_pool contract: submit returns an id and the job ends", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_pool/submit",
        make_blob(std::string(32, 'a')),
        5,
        env.options().input_size_boundary)};

    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};

    // The id is new, and names the run in the job store and in the mirror.
    REQUIRE_FALSE(id.empty());
    REQUIRE(env.jobs().create_run_calls() == 1);
    REQUIRE(env.jobs().peek_id(job.key) == std::optional<job_id>{id});
    REQUIRE(env.jobs().is_tracker(id, env.options().client_id));
    REQUIRE(env.dispatch().dispatch_calls() == 1);

    // The orchestrator observes the job through the mirror to succeeded.
    non_caching_request_resolution_context ctx{env.resources()};
    job_record const record{
        cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))};
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(record.id == id);
    REQUIRE(record.key == job.key);

    // The result is in the pool CAS, and the association is in the pool AC.
    auto const assoc{cppcoro::sync_wait(env.pool().ac().get(job.key))};
    REQUIRE(assoc.has_value());
    REQUIRE(*assoc == record.output_digest);
    auto const content{
        cppcoro::sync_wait(env.pool().cas().get(record.output_digest))};
    REQUIRE(content.has_value());
    REQUIRE(
        to_string(deserialize_value<blob>(*content))
        == "concat[" + std::string(32, 'a') + "]:5");

    // The polls read only the mirror.
    REQUIRE(env.jobs().get_record_calls() == 0);
    REQUIRE(env.jobs().get_records_calls() == 0);
}

TEST_CASE("aws_pool contract: cancel returns with no error", tag)
{
    fake_aws_pool_options options;
    options.start_delay = held_start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_pool/cancel",
        make_blob(std::string(32, 'b')),
        6,
        env.options().input_size_boundary)};
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};

    // This form of the cancel is a best-effort no-op.
    REQUIRE_NOTHROW(cppcoro::sync_wait(env.pool().cancel(id)));
    REQUIRE_NOTHROW(cppcoro::sync_wait(env.pool().cancel("no-such-job")));
    auto const status{env.status_view().find_job_status(job.key)};
    REQUIRE(status.has_value());
    REQUIRE(status->status == job_status::queued);
}

TEST_CASE("aws_pool contract: an action cache hit gives no submit", tag)
{
    fake_aws_pool_env env;
    reset_mixed_tree_counts();

    // A pooled leaf whose result is in the pool storage already, as the
    // AWS side leaves it after an earlier run.
    seri_catalog cat{env.resources().get_seri_registry()};
    auto req{rq_function(
        mixed_tree_props{request_uuid{"aws_pool/ac_hit"}},
        mixed_tree_concat,
        make_blob(std::string(32, 'c')),
        8)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{env.options().pool_name});
    request_key const key{get_unique_string(*req.get_captured_id())};

    blob const seeded_value{make_blob("seeded result")};
    blob const seeded_content{serialize_value(seeded_value, true)};
    digest const seeded_digest{digest_of(seeded_content)};
    cppcoro::sync_wait(env.cas().put(seeded_digest, seeded_content));
    cppcoro::sync_wait(env.ac().put(key, seeded_digest));

    non_caching_request_resolution_context ctx{env.resources()};
    blob const result{cppcoro::sync_wait(resolve_request(ctx, req))};

    REQUIRE(to_string(result) == "seeded result");
    REQUIRE(env.jobs().create_run_calls() == 0);
    REQUIRE(env.dispatch().dispatch_calls() == 0);
    REQUIRE(mixed_tree_concat_runs == 0);
    REQUIRE_FALSE(env.status_view().find_job_status(key).has_value());
}

TEST_CASE("aws_pool dispatch failure: no tracker entry, no mirror entry", tag)
{
    fake_aws_pool_env env;
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_pool/dispatch_failure",
        make_blob(std::string(32, 'd')),
        9,
        env.options().input_size_boundary)};
    std::string const& client{env.options().client_id};

    // Each dispatch error, and the error class that submit must throw. A
    // different error becomes an aws_transport_error. The two AWS error
    // classes pass through with no change.
    SECTION("a generic error becomes a transport error")
    {
        env.dispatch().set_dispatch_error(
            std::make_exception_ptr(std::runtime_error{"queue is down"}));
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(env.pool().submit(job.spec)),
            aws_transport_error);
    }
    SECTION("a transport error passes through")
    {
        env.dispatch().set_dispatch_error(std::make_exception_ptr(
            aws_transport_error{"injected transport fault"}));
        REQUIRE_THROWS_MATCHES(
            cppcoro::sync_wait(env.pool().submit(job.spec)),
            aws_transport_error,
            Catch::Matchers::Message("injected transport fault"));
    }
    SECTION("a credential expiry passes through")
    {
        env.dispatch().set_dispatch_error(std::make_exception_ptr(
            aws_credentials_expired_error{"injected expiry"}));
        REQUIRE_THROWS_MATCHES(
            cppcoro::sync_wait(env.pool().submit(job.spec)),
            aws_credentials_expired_error,
            Catch::Matchers::Message("injected expiry"));
    }

    // The run was made, then the clean-up removed this client.
    REQUIRE(env.dispatch().dispatch_calls() == 1);
    REQUIRE(env.dispatch().started_jobs() == 0);
    REQUIRE(env.jobs().create_run_calls() == 1);
    REQUIRE(env.jobs().unregister_tracker_calls() == 1);
    auto const id{env.jobs().peek_id(job.key)};
    REQUIRE(id.has_value());
    REQUIRE_FALSE(env.jobs().is_tracker(*id, client));
    REQUIRE_FALSE(
        cppcoro::sync_wait(env.mirror().exists(job_record_key(*id))));
    REQUIRE_FALSE(
        cppcoro::sync_wait(env.mirror().get(job_record_key(*id))).has_value());
    REQUIRE_FALSE(env.status_view().find_job_status(job.key).has_value());
}

TEST_CASE("aws_pool status view: find_job_status gives the seeded record", tag)
{
    fake_aws_pool_options options;
    options.start_delay = held_start_delay;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_pool/status_view",
        make_blob(std::string(32, 'e')),
        10,
        env.options().input_size_boundary)};

    REQUIRE_FALSE(env.status_view().find_job_status(job.key).has_value());
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};

    // The seeded record: queued, attempt 1, confirmed.
    auto const seeded{env.status_view().find_job_status(job.key)};
    REQUIRE(seeded.has_value());
    REQUIRE(seeded->id == id);
    REQUIRE(seeded->key == job.key);
    REQUIRE(seeded->status == job_status::queued);
    REQUIRE(seeded->attempt == 1);
    REQUIRE_FALSE(seeded->wait_reason.has_value());
    REQUIRE(seeded->confidence == status_confidence::confirmed);
    REQUIRE(seeded->reason == staleness_reason::none);
    REQUIRE(seeded->error.empty());

    // The mirror gives the plain record to the orchestrator.
    auto const bytes{cppcoro::sync_wait(
        env.pool().mutable_store().get(job_record_key(id)))};
    REQUIRE(bytes.has_value());
    job_record const plain{deserialize_job_record(*bytes)};
    REQUIRE(plain.id == id);
    REQUIRE(plain.status == job_status::queued);

    // A record that the AWS side writes reaches the view through the
    // channel, the sync component, and the mirror: a requeue at version 2
    // and attempt 2.
    auto requeue{env.jobs().peek_record(id).value()};
    requeue.version = 2;
    requeue.attempt = 2;
    requeue.wait_reason = "retry";
    REQUIRE(cppcoro::sync_wait(env.jobs().write_status(requeue)));
    REQUIRE(env.wait_for_status_sync());
    auto const requeued{env.status_view().find_job_status(job.key)};
    REQUIRE(requeued.has_value());
    REQUIRE(requeued->status == job_status::queued);
    REQUIRE(requeued->attempt == 2);
    REQUIRE(requeued->wait_reason == std::optional<std::string>{"retry"});

    // The view reads no AWS state.
    REQUIRE(env.jobs().get_record_calls() == 0);
}

TEST_CASE("aws_pool polls read only the mirror during a queued wait", tag)
{
    fake_aws_pool_options options;
    options.start_delay = std::chrono::minutes{30};
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto job{make_concat_job(
        cat,
        env.pool(),
        "aws_pool/poll_mirror",
        make_blob(std::string(32, 'f')),
        11,
        env.options().input_size_boundary)};
    job_id const id{cppcoro::sync_wait(env.pool().submit(job.spec))};

    // The observe loop polls the queued job many times. The clock moves
    // only after a real wait, thus the loop polls before the job runs.
    non_caching_request_resolution_context ctx{env.resources()};
    auto mover{std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(std::chrono::milliseconds{300});
        env.clock().advance(std::chrono::minutes{30});
    })};
    job_record const record{
        cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))};
    mover.get();

    REQUIRE(record.status == job_status::succeeded);
    // The polls read only the mirror. The clock moved 30 minutes, which is
    // more than the reconciliation interval of 15 minutes. Thus, the sync
    // component can do one sweep, with one get_records call.
    REQUIRE(env.jobs().get_record_calls() == 0);
    REQUIRE(env.jobs().get_records_calls() <= 1);
}
