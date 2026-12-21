#include <cradle/plugins/pool/aws/pool_registration.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/status_sync.h>

#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][aws_pool_registration]";

// The fake factories, with a record of each call in call order, and the
// config that each call received.
struct counting_factories
{
    std::vector<std::string> calls;
    std::vector<remote_storage_config> storage_configs;
    std::vector<dispatch_config> dispatch_configs;
    std::vector<remote_storage_config> channel_configs;
    std::vector<std::string> channel_names;
    cas_intf* cas{nullptr};
    ac_intf* ac{nullptr};
    fake_job_store* jobs{nullptr};
    fake_dispatch* dispatch{nullptr};

    // Returns factories that record each call, then make a fake.
    aws_pool_factories
    make(inner_resources& resources, test_clock& clock)
    {
        auto fakes{make_fake_aws_pool_factories(
            resources,
            clock,
            std::chrono::milliseconds{0},
            &cas,
            &ac,
            &jobs,
            &dispatch)};
        aws_pool_factories counting;
        counting.make_cas
            = [this, f = fakes.make_cas](remote_storage_config config) {
                  calls.push_back("cas");
                  storage_configs.push_back(config);
                  return f(std::move(config));
              };
        counting.make_ac
            = [this, f = fakes.make_ac](remote_storage_config config) {
                  calls.push_back("ac");
                  storage_configs.push_back(config);
                  return f(std::move(config));
              };
        counting.make_job_store = [this, f = fakes.make_job_store](
                                      remote_storage_config config,
                                      aws_job_store_settings settings) {
            calls.push_back("job_store");
            storage_configs.push_back(config);
            return f(std::move(config), settings);
        };
        counting.make_status_channel
            = [this, f = fakes.make_status_channel](
                  remote_storage_config config, std::string name) {
                  calls.push_back("status_channel");
                  channel_configs.push_back(config);
                  channel_names.push_back(name);
                  return f(std::move(config), std::move(name));
              };
        counting.make_dispatch
            = [this, f = fakes.make_dispatch](dispatch_config config) {
                  calls.push_back("dispatch");
                  dispatch_configs.push_back(config);
                  return f(std::move(config));
              };
        // The clock is not counted. It gives the time of the test clock.
        counting.make_clock = fakes.make_clock;
        return counting;
    }
};

// Returns a valid config for the AWS pool.
service_config_map
make_valid_config()
{
    return make_fake_aws_pool_config(fake_aws_pool_options{});
}

// Requires that registration with config throws config_error, calls no
// factory, and registers no pool.
void
require_rejected(service_config_map const& config)
{
    test_clock clock;
    inner_resources resources{service_config{config}};
    counting_factories factories;
    REQUIRE_THROWS_AS(
        register_aws_pool_from_config(
            resources, factories.make(resources, clock)),
        config_error);
    REQUIRE(factories.calls.empty());
    REQUIRE_THROWS_AS(resources.pool(), std::logic_error);
}

// Requires that registration with config succeeds.
void
require_accepted(service_config_map const& config)
{
    test_clock clock;
    inner_resources resources{service_config{config}};
    counting_factories factories;
    REQUIRE_NOTHROW(register_aws_pool_from_config(
        resources, factories.make(resources, clock)));
    REQUIRE(factories.calls.size() == 5);
    REQUIRE_NOTHROW(resources.pool());
}

} // namespace

TEST_CASE("aws pool registration builds the pool on the factories", tag)
{
    test_clock clock;
    fake_aws_pool_options const options;
    inner_resources resources{
        service_config{make_fake_aws_pool_config(options)}};
    counting_factories factories;

    register_aws_pool_from_config(resources, factories.make(resources, clock));

    // The dispatcher calls each factory one time, in the documented order.
    REQUIRE(
        factories.calls
        == std::vector<std::string>{
            "cas", "ac", "job_store", "status_channel", "dispatch"});

    // Each factory receives the configured values.
    REQUIRE(factories.storage_configs.size() == 3);
    auto const& cas_config{factories.storage_configs[0]};
    REQUIRE(cas_config.store_name == options.pool_name + "/cas");
    REQUIRE(cas_config.region == "eu-west-1");
    REQUIRE(cas_config.resource_id == "fake-cas");
    REQUIRE(factories.storage_configs[1].resource_id == "fake-ac");
    REQUIRE(factories.storage_configs[2].resource_id == "fake-jobs");
    REQUIRE(factories.dispatch_configs.size() == 1);
    REQUIRE(
        factories.dispatch_configs[0].dispatch_name
        == options.pool_name + "/dispatch");
    REQUIRE(factories.dispatch_configs[0].resource_id == "fake-dispatch");

    // The status channel factory receives the name from the prefix and the
    // client id.
    REQUIRE(
        factories.channel_names
        == std::vector<std::string>{"fake-status-" + options.client_id});
    REQUIRE(factories.channel_configs.size() == 1);
    REQUIRE(
        factories.channel_configs[0].store_name
        == options.pool_name + "/status_channel");
    REQUIRE(
        factories.channel_configs[0].resource_id
        == "fake-status-" + options.client_id);

    // The pool is the default pool, refers to the made stores, gives the
    // local status mirror from mutable_store(), and realizes the view.
    pool_intf& pool{resources.pool()};
    REQUIRE(&resources.pool(options.pool_name) == &pool);
    REQUIRE(pool.name() == options.pool_name);
    REQUIRE(&pool.cas() == factories.cas);
    REQUIRE(&pool.ac() == factories.ac);
    REQUIRE(
        dynamic_cast<local_status_mirror*>(&pool.mutable_store()) != nullptr);
    REQUIRE(dynamic_cast<pool_job_status_view_intf*>(&pool) != nullptr);

    // The pool has a status sync component, which runs. The pool stops it
    // before it is destroyed. This test stops it first.
    auto* const sync{find_aws_status_sync(pool)};
    REQUIRE(sync != nullptr);
    REQUIRE(sync->state() == sync_state::live);
    cppcoro::sync_wait(sync->shutdown());
    REQUIRE(sync->state() == sync_state::stopped);
}

TEST_CASE("aws pool registration rejects a status channel name above 80", tag)
{
    // The name is the prefix, then the client id. A name of 80 characters
    // is accepted, and a name of 81 characters is rejected before a
    // factory call.
    std::string const client_id{"client_a"};
    auto config{make_valid_config()};
    config[aws_pool_config_keys::CLIENT_ID] = client_id;

    config[aws_pool_config_keys::STATUS_QUEUE_PREFIX]
        = std::string(81 - client_id.size(), 'p');
    require_rejected(config);

    config[aws_pool_config_keys::STATUS_QUEUE_PREFIX]
        = std::string(80 - client_id.size(), 'p');
    test_clock clock;
    inner_resources resources{service_config{config}};
    counting_factories factories;
    // The fake hub accepts only its own prefix. Thus, this factory makes a
    // channel on a separate hub.
    auto made{factories.make(resources, clock)};
    auto hub{std::make_shared<fake_channel_hub>(
        clock, std::string(80 - client_id.size(), 'p'))};
    made.make_status_channel
        = [&factories, hub](remote_storage_config, std::string name) {
              factories.calls.push_back("status_channel");
              factories.channel_names.push_back(name);
              return hub->open_channel(name);
          };
    REQUIRE_NOTHROW(register_aws_pool_from_config(resources, made));
    REQUIRE(factories.calls.size() == 5);
    REQUIRE(factories.channel_names.size() == 1);
    REQUIRE(factories.channel_names[0].size() == 80);
    REQUIRE(
        factories.channel_names[0]
        == std::string(80 - client_id.size(), 'p') + client_id);
}

TEST_CASE("aws pool registration rejects aws/receive_wait_s above 20", tag)
{
    auto config{make_valid_config()};
    config[aws_pool_config_keys::RECEIVE_WAIT_S] = std::size_t{21};
    require_rejected(config);

    config[aws_pool_config_keys::RECEIVE_WAIT_S] = std::size_t{0};
    require_rejected(config);

    config[aws_pool_config_keys::RECEIVE_WAIT_S] = std::size_t{20};
    require_accepted(config);
}

TEST_CASE(
    "aws pool registration rejects aws/inflight_stale_after_h below 13", tag)
{
    auto config{make_valid_config()};
    config[aws_pool_config_keys::INFLIGHT_STALE_AFTER_H] = std::size_t{12};
    require_rejected(config);

    config[aws_pool_config_keys::INFLIGHT_STALE_AFTER_H] = std::size_t{13};
    require_accepted(config);
}

TEST_CASE("aws pool registration rejects a missing necessary key", tag)
{
    std::vector<std::string> const necessary_keys{
        pool_config_keys::NAME,
        aws_pool_config_keys::REGION,
        aws_pool_config_keys::CAS_RESOURCE,
        aws_pool_config_keys::AC_RESOURCE,
        aws_pool_config_keys::MUTABLE_RESOURCE,
        aws_pool_config_keys::DISPATCH_RESOURCE,
        aws_pool_config_keys::STATUS_QUEUE_PREFIX,
        aws_pool_config_keys::CLIENT_ID};
    for (auto const& key : necessary_keys)
    {
        INFO("key " << key);
        auto absent{make_valid_config()};
        absent.erase(key);
        require_rejected(absent);

        auto empty{make_valid_config()};
        empty[key] = std::string{};
        require_rejected(empty);
    }
}

TEST_CASE("aws pool registration ignores a foreign pool/factory value", tag)
{
    for (std::string const& factory :
         {pool_config_values::LOCAL_POOL, std::string{"other_pool"}})
    {
        INFO("pool/factory " << factory);
        auto config{make_valid_config()};
        config[pool_config_keys::FACTORY] = factory;
        test_clock clock;
        inner_resources resources{service_config{config}};
        counting_factories factories;
        REQUIRE_NOTHROW(register_aws_pool_from_config(
            resources, factories.make(resources, clock)));
        REQUIRE(factories.calls.empty());
        REQUIRE_THROWS_AS(resources.pool(), std::logic_error);
    }

    // An absent pool/factory key gives the same result.
    auto config{make_valid_config()};
    config.erase(pool_config_keys::FACTORY);
    test_clock clock;
    inner_resources resources{service_config{config}};
    counting_factories factories;
    REQUIRE_NOTHROW(register_aws_pool_from_config(
        resources, factories.make(resources, clock)));
    REQUIRE(factories.calls.empty());
    REQUIRE_THROWS_AS(resources.pool(), std::logic_error);
}

TEST_CASE("aws pool registration: the default factories are stubs", tag)
{
    // In this build, the remote adapters are not available. Thus, the
    // default factories throw config_error, and no pool is registered.
    inner_resources resources{service_config{make_valid_config()}};
    REQUIRE_THROWS_MATCHES(
        register_aws_pool_from_config(resources),
        config_error,
        Catch::Matchers::Predicate<config_error>(
            [](config_error const& e) {
                std::string const what{e.what()};
                return what.find("make_aws_cas_store") != std::string::npos
                       && what.find("not available in this build")
                              != std::string::npos;
            },
            "names the CAS stub"));
    REQUIRE_THROWS_AS(resources.pool(), std::logic_error);
}
