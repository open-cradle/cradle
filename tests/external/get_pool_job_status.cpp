#include <cradle/external_job_status.h>

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <catch2/catch.hpp>
#include <cppcoro/task.hpp>
#include <fmt/format.h>

#include <cradle/external/external_api_impl.h>
#include <cradle/external_api.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/inner/storage/storage_config_keys.h>
#include <cradle/inner/storage/storage_registration.h>
#include <cradle/plugins/pool/local/pool_registration.h>

using namespace cradle;

namespace {

char const tag[] = "[external][pool_job_status]";

std::string const local_pool_name{"ext_local_pool"};

// Starts a real service. When with_local_pool is true, the JSON config
// selects the in-memory stores and a local pool, and the function registers
// them on the service core as a deployment does.
external::api_service
start_test_service(bool with_local_pool)
{
    std::string json_config{R"({ "disk_cache/start_empty": true })"};
    if (with_local_pool)
    {
        json_config = fmt::format(
            R"({{ "disk_cache/start_empty": true, )"
            R"("{}": "{}", "{}": "{}", "{}": "{}", "{}": "{}", "{}": "{}" }})",
            storage_config_keys::CAS_FACTORY,
            storage_config_values::MEMORY_CAS,
            storage_config_keys::AC_FACTORY,
            storage_config_values::MEMORY_AC,
            storage_config_keys::MUTABLE_STORE_FACTORY,
            storage_config_values::MEMORY_MUTABLE_STORE,
            pool_config_keys::FACTORY,
            pool_config_values::LOCAL_POOL,
            pool_config_keys::NAME,
            local_pool_name);
    }
    external::api_service service{
        external::start_service(std::move(json_config))};
    if (with_local_pool)
    {
        auto& core{service.impl().get_service_core()};
        register_storage_from_config(core);
        register_local_pool_from_config(core);
    }
    return service;
}

// A pool double that also realizes the optional status view. It owns its
// in-memory stores. It does not run jobs. The test sets the tracked statuses
// directly.
class status_view_pool final : public pool_intf,
                               public pool_job_status_view_intf
{
 public:
    explicit status_view_pool(std::string name) : name_{std::move(name)}
    {
    }

    std::string const&
    name() const override
    {
        return name_;
    }

    cas_intf&
    cas() override
    {
        return *cas_;
    }

    ac_intf&
    ac() override
    {
        return *ac_;
    }

    mutable_store_intf&
    mutable_store() override
    {
        return *store_;
    }

    cppcoro::task<job_id>
    submit(job_spec) override
    {
        throw std::logic_error("status_view_pool does not run jobs");
        co_return job_id{};
    }

    cppcoro::task<void>
    cancel(job_id) override
    {
        co_return;
    }

    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override
    {
        auto const it{tracked.find(key)};
        if (it == tracked.end())
        {
            return std::nullopt;
        }
        return it->second;
    }

    // The statuses that this pool tracks, by request key.
    std::map<request_key, pool_job_status> tracked;

 private:
    std::string name_;
    std::unique_ptr<cas_intf> cas_{make_memory_cas("view_cas")};
    std::unique_ptr<ac_intf> ac_{make_memory_ac("view_ac")};
    std::unique_ptr<mutable_store_intf> store_{
        make_memory_mutable_store("view_store")};
};

} // namespace

TEST_CASE("get_pool_job_status gives no status for a local pool", tag)
{
    // The local pool does not realize the status view. The function must
    // find the pool by name and return std::nullopt, also for a key that
    // the pool does not know.
    auto service{start_test_service(true)};

    auto const status{external::get_pool_job_status(
        service, local_pool_name, "some/request/key")};

    REQUIRE_FALSE(status.has_value());
}

TEST_CASE("get_pool_job_status throws for an unknown pool name", tag)
{
    SECTION("the service has no pool")
    {
        auto service{start_test_service(false)};
        REQUIRE_THROWS_AS(
            external::get_pool_job_status(service, "no_such_pool", "key"),
            std::logic_error);
    }
    SECTION("the service has a pool with a different name")
    {
        auto service{start_test_service(true)};
        REQUIRE_THROWS_AS(
            external::get_pool_job_status(service, "no_such_pool", "key"),
            std::logic_error);
        // The pool with the correct name stays available.
        REQUIRE_FALSE(
            external::get_pool_job_status(service, local_pool_name, "key")
                .has_value());
    }
}

TEST_CASE("get_pool_job_status copies the status of a status view", tag)
{
    // A pool that realizes the status view supplies a status. The function
    // must copy each value into the API status, and must return
    // std::nullopt for a key that the pool does not track.
    auto service{start_test_service(false)};
    auto pool_ptr{std::make_unique<status_view_pool>("view_pool")};
    auto& pool{*pool_ptr};
    service.impl().get_service_core().set_pool(std::move(pool_ptr));

    SECTION("a failed job with a staleness indication")
    {
        pool_job_status tracked;
        tracked.id = "job-42";
        tracked.key = "leaf/failed";
        tracked.status = job_status::failed;
        tracked.attempt = 3;
        tracked.wait_reason = std::nullopt;
        tracked.confidence = status_confidence::possibly_stale;
        tracked.reason = staleness_reason::disconnected;
        tracked.error = "provider error";
        pool.tracked[tracked.key] = tracked;

        auto const status{external::get_pool_job_status(
            service, "view_pool", "leaf/failed")};

        REQUIRE(status.has_value());
        REQUIRE(status->job_id == "job-42");
        REQUIRE(status->state == external::api_job_state::failed);
        REQUIRE(status->attempt == 3);
        REQUIRE_FALSE(status->wait_reason.has_value());
        REQUIRE(
            status->confidence
            == external::api_status_confidence::possibly_stale);
        REQUIRE(
            status->staleness_reason
            == external::api_staleness_reason::disconnected);
        REQUIRE(status->error == "provider error");
    }

    SECTION("a queued job with a wait reason")
    {
        pool_job_status tracked;
        tracked.id = "job-7";
        tracked.key = "leaf/queued";
        tracked.status = job_status::queued;
        tracked.attempt = 2;
        tracked.wait_reason = "retry";
        pool.tracked[tracked.key] = tracked;

        auto const status{external::get_pool_job_status(
            service, "view_pool", "leaf/queued")};

        REQUIRE(status.has_value());
        REQUIRE(status->state == external::api_job_state::queued);
        REQUIRE(status->attempt == 2);
        REQUIRE(status->wait_reason == std::optional<std::string>{"retry"});
        REQUIRE(
            status->confidence == external::api_status_confidence::confirmed);
        REQUIRE(
            status->staleness_reason == external::api_staleness_reason::none);
    }

    SECTION("each job status maps to the related API state")
    {
        std::pair<job_status, external::api_job_state> const pairs[]{
            {job_status::queued, external::api_job_state::queued},
            {job_status::running, external::api_job_state::running},
            {job_status::succeeded, external::api_job_state::succeeded},
            {job_status::failed, external::api_job_state::failed},
            {job_status::cancelled, external::api_job_state::cancelled},
        };
        for (auto const& [inner_status, api_state] : pairs)
        {
            pool_job_status tracked;
            tracked.id = "job-state";
            tracked.key = "leaf/state";
            tracked.status = inner_status;
            pool.tracked[tracked.key] = tracked;
            auto const status{external::get_pool_job_status(
                service, "view_pool", "leaf/state")};
            REQUIRE(status.has_value());
            REQUIRE(status->state == api_state);
        }
    }

    SECTION("each confidence and staleness reason maps to the API value")
    {
        std::pair<status_confidence, external::api_status_confidence> const
            confidences[]{
                {status_confidence::confirmed,
                 external::api_status_confidence::confirmed},
                {status_confidence::possibly_stale,
                 external::api_status_confidence::possibly_stale},
                {status_confidence::unknown,
                 external::api_status_confidence::unknown},
            };
        std::pair<staleness_reason, external::api_staleness_reason> const
            reasons[]{
                {staleness_reason::none, external::api_staleness_reason::none},
                {staleness_reason::disconnected,
                 external::api_staleness_reason::disconnected},
                {staleness_reason::resynchronizing,
                 external::api_staleness_reason::resynchronizing},
                {staleness_reason::restarted,
                 external::api_staleness_reason::restarted},
                {staleness_reason::credentials_expired,
                 external::api_staleness_reason::credentials_expired},
            };
        for (auto const& [inner_confidence, api_confidence] : confidences)
        {
            for (auto const& [inner_reason, api_reason] : reasons)
            {
                pool_job_status tracked;
                tracked.id = "job-staleness";
                tracked.key = "leaf/staleness";
                tracked.status = job_status::running;
                tracked.confidence = inner_confidence;
                tracked.reason = inner_reason;
                pool.tracked[tracked.key] = tracked;
                auto const status{external::get_pool_job_status(
                    service, "view_pool", "leaf/staleness")};
                REQUIRE(status.has_value());
                REQUIRE(status->confidence == api_confidence);
                REQUIRE(status->staleness_reason == api_reason);
            }
        }
    }

    SECTION("a key that the pool does not track gives no status")
    {
        REQUIRE_FALSE(
            external::get_pool_job_status(service, "view_pool", "leaf/none")
                .has_value());
    }
}
