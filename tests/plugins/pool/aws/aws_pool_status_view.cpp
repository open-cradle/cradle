#include <cradle/external_job_status.h>

#include <chrono>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include <cradle/external/external_api_impl.h>
#include <cradle/external_api.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/pool_registration.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "mixed_tree.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][status_view]";

std::string const pool_name{"aws_status_pool"};
std::size_t const boundary{16};

// A pooled provider that always fails, for the error value.
cppcoro::task<blob>
failing_leaf(context_intf&, int)
{
    throw std::runtime_error{"intentional provider failure"};
    co_return blob{};
}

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
        pool_name,
        pool_config_keys::INPUT_SIZE_BOUNDARY,
        boundary,
        aws_pool_config_keys::REGION,
        aws_pool_config_keys::CAS_RESOURCE,
        aws_pool_config_keys::AC_RESOURCE,
        aws_pool_config_keys::MUTABLE_RESOURCE,
        aws_pool_config_keys::DISPATCH_RESOURCE,
        aws_pool_config_keys::STATUS_QUEUE_PREFIX,
        aws_pool_config_keys::CLIENT_ID)};
    return external::start_service(json_config);
}

// Gives the status of key through the C++ API.
std::optional<external::api_job_status>
api_status(external::api_service& service, request_key const& key)
{
    return external::get_pool_job_status(service, pool_name, key);
}

} // namespace

TEST_CASE("aws pool status view: status and attempt are separate values", tag)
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
            core, clock, std::chrono::hours{1}, &cas, &ac, &jobs, &dispatch));
    pool_intf& pool{core.pool(pool_name)};
    jobs->set_mirror(
        &dynamic_cast<local_status_mirror&>(pool.mutable_store()));

    seri_catalog cat{core.get_seri_registry()};
    auto job{make_concat_job(
        cat,
        pool,
        "aws_status_view/concat",
        make_blob(std::string(32, 'i')),
        14,
        boundary)};

    // An unknown key gives no status.
    REQUIRE_FALSE(api_status(service, job.key).has_value());

    // The submitted job: queued at attempt 1, confirmed.
    job_id const id{cppcoro::sync_wait(pool.submit(job.spec))};
    auto const queued{api_status(service, job.key)};
    REQUIRE(queued.has_value());
    REQUIRE(queued->job_id == id);
    REQUIRE(queued->state == external::api_job_state::queued);
    REQUIRE(queued->attempt == 1);
    REQUIRE_FALSE(queued->wait_reason.has_value());
    REQUIRE(queued->confidence == external::api_status_confidence::confirmed);
    REQUIRE(queued->staleness_reason == external::api_staleness_reason::none);
    REQUIRE(queued->error.empty());

    // A requeue that the AWS side writes: the state stays queued, and the
    // attempt changes to 2.
    auto requeue{jobs->peek_record(id).value()};
    requeue.version = 2;
    requeue.attempt = 2;
    requeue.wait_reason = "retry";
    REQUIRE(cppcoro::sync_wait(jobs->write_status(requeue)));
    auto const requeued{api_status(service, job.key)};
    REQUIRE(requeued.has_value());
    REQUIRE(requeued->state == external::api_job_state::queued);
    REQUIRE(requeued->attempt == 2);
    REQUIRE(requeued->wait_reason == std::optional<std::string>{"retry"});

    // A worker becomes free. The state changes to succeeded, and the
    // attempt stays 2.
    clock.advance(std::chrono::hours{1});
    REQUIRE(wait_for_condition([&] {
        auto const status{api_status(service, job.key)};
        return status && status->state == external::api_job_state::succeeded;
    }));
    auto const done{api_status(service, job.key)};
    REQUIRE(done.has_value());
    REQUIRE(done->attempt == 2);
    REQUIRE(done->error.empty());
    REQUIRE(done->confidence == external::api_status_confidence::confirmed);

    // A failed job gives the error text as a separate value.
    auto failing_req{rq_function(
        mixed_tree_props{request_uuid{"aws_status_view/failing"}},
        failing_leaf,
        1)};
    cat.register_resolver(failing_req);
    request_key const failing_key{
        get_unique_string(*failing_req.get_captured_id())};
    job_spec failing_spec;
    failing_spec.provider = failing_req.get_essentials()->uuid_str;
    failing_spec.key = failing_key;
    failing_spec.inputs.push_back(inline_input{serialize_value(1, true)});
    cppcoro::sync_wait(pool.submit(std::move(failing_spec)));
    clock.advance(std::chrono::hours{1});
    REQUIRE(wait_for_condition([&] {
        auto const status{api_status(service, failing_key)};
        return status && status->state == external::api_job_state::failed;
    }));
    auto const failed{api_status(service, failing_key)};
    REQUIRE(failed.has_value());
    REQUIRE(failed->attempt == 1);
    REQUIRE_FALSE(failed->error.empty());

    // The status reads no AWS state.
    REQUIRE(jobs->get_record_calls() == 0);
    dispatch->stop();
}
