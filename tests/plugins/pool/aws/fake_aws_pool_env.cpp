#include "fake_aws_pool_env.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/pool_registration.h>
#include <cradle/plugins/pool/aws/status_sync.h>

#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "fault_injecting_mutable_store.h"

namespace cradle {

service_config_map
make_fake_aws_pool_config(fake_aws_pool_options const& options)
{
    service_config_map config{make_inner_tests_config().get_config_map()};
    config[pool_config_keys::FACTORY] = aws_pool_config_values::AWS_POOL;
    config[pool_config_keys::NAME] = options.pool_name;
    config[pool_config_keys::INPUT_SIZE_BOUNDARY]
        = options.input_size_boundary;
    config[aws_pool_config_keys::REGION] = std::string{"eu-west-1"};
    config[aws_pool_config_keys::CAS_RESOURCE] = std::string{"fake-cas"};
    config[aws_pool_config_keys::AC_RESOURCE] = std::string{"fake-ac"};
    config[aws_pool_config_keys::MUTABLE_RESOURCE] = std::string{"fake-jobs"};
    config[aws_pool_config_keys::DISPATCH_RESOURCE]
        = std::string{"fake-dispatch"};
    config[aws_pool_config_keys::STATUS_QUEUE_PREFIX]
        = std::string{"fake-status-"};
    config[aws_pool_config_keys::CLIENT_ID] = options.client_id;
    if (options.mirror_durable != nullptr)
    {
        config[aws_pool_config_keys::MIRROR_STORE] = options.mirror_store_name;
    }
    if (options.credential_profile)
    {
        config[aws_pool_config_keys::CREDENTIAL_SOURCE]
            = std::string{"profile"};
        config[aws_pool_config_keys::CREDENTIAL_PROFILE]
            = *options.credential_profile;
    }
    return config;
}

aws_pool_factories
make_fake_aws_pool_factories(
    inner_resources& resources,
    test_clock& clock,
    std::chrono::milliseconds start_delay,
    cas_intf** cas,
    ac_intf** ac,
    fake_job_store** jobs,
    fake_dispatch** dispatch)
{
    // The hub uses the prefix of make_fake_aws_pool_config.
    auto hub{std::make_shared<fake_channel_hub>(clock, "fake-status-")};
    aws_pool_factories factories;
    factories.make_cas = [cas](remote_storage_config config) {
        auto store{make_memory_cas(config.store_name)};
        *cas = store.get();
        return store;
    };
    factories.make_ac = [ac](remote_storage_config config) {
        auto store{make_memory_ac(config.store_name)};
        *ac = store.get();
        return store;
    };
    factories.make_job_store
        = [jobs, hub](remote_storage_config config, aws_job_store_settings) {
              auto store{std::make_unique<fake_job_store>(config.store_name)};
              store->set_hub(hub);
              *jobs = store.get();
              return std::unique_ptr<authoritative_job_store_intf>{
                  std::move(store)};
          };
    factories.make_status_channel
        = [hub](remote_storage_config, std::string channel_name) {
              return hub->open_channel(channel_name);
          };
    factories.make_dispatch
        = [&resources, &clock, start_delay, cas, ac, jobs, dispatch](
              dispatch_config config) {
              if (*cas == nullptr || *ac == nullptr || *jobs == nullptr)
              {
                  throw std::logic_error{
                      "the dispatch factory ran before the other factories"};
              }
              auto fake{std::make_unique<fake_dispatch>(
                  resources,
                  **cas,
                  **ac,
                  **jobs,
                  clock,
                  start_delay,
                  config.dispatch_name)};
              *dispatch = fake.get();
              return std::unique_ptr<job_dispatch_intf>{std::move(fake)};
          };
    factories.make_clock = [&clock] { return make_test_clock_ref(clock); };
    return factories;
}

fake_aws_pool_env::fake_aws_pool_env(fake_aws_pool_options options)
    : options_{std::move(options)},
      resources_{std::make_unique<inner_resources>(
          service_config{make_fake_aws_pool_config(options_)})}
{
    if (options_.mirror_durable != nullptr)
    {
        auto faults{std::make_unique<fault_injecting_mutable_store>(
            options_.mirror_store_name, *options_.mirror_durable)};
        mirror_faults_ = faults.get();
        resources_->set_mutable_store(std::move(faults));
    }
    register_aws_pool_from_config(
        *resources_,
        make_fake_aws_pool_factories(
            *resources_,
            clock_,
            options_.start_delay,
            &cas_,
            &ac_,
            &jobs_,
            &dispatch_));
    mirror_ = &dynamic_cast<local_status_mirror&>(
        resources_->pool(options_.pool_name).mutable_store());
    sync_ = find_aws_status_sync(resources_->pool(options_.pool_name));
    if (sync_ == nullptr)
    {
        throw std::logic_error{"the AWS pool has no status sync component"};
    }
}

fake_aws_pool_env::~fake_aws_pool_env()
{
    // The pool also stops the sync component before it is destroyed. This
    // explicit stop makes sure that the sync component does not apply a
    // write of the fake dispatch while the dispatch stops.
    stop_sync();
    if (dispatch_ != nullptr)
    {
        dispatch_->stop();
    }
}

void
fake_aws_pool_env::stop_sync()
{
    if (sync_ != nullptr)
    {
        cppcoro::sync_wait(sync_->shutdown());
    }
}

fault_injecting_mutable_store&
fake_aws_pool_env::mirror_faults()
{
    if (mirror_faults_ == nullptr)
    {
        throw std::logic_error{"the environment has no mirror store"};
    }
    return *mirror_faults_;
}

fake_channel_hub&
fake_aws_pool_env::hub()
{
    return *jobs_->hub();
}

fake_status_channel&
fake_aws_pool_env::channel()
{
    return hub().channel_for(options_.client_id);
}

bool
fake_aws_pool_env::wait_for_status_sync()
{
    return channel().wait_for_idle_receive() != 0;
}

pool_intf&
fake_aws_pool_env::pool()
{
    return resources_->pool(options_.pool_name);
}

pool_job_status_view_intf const&
fake_aws_pool_env::status_view()
{
    return dynamic_cast<pool_job_status_view_intf const&>(pool());
}

} // namespace cradle
