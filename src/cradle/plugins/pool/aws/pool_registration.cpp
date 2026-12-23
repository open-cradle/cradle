#include <cradle/plugins/pool/aws/pool_registration.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <cppcoro/sync_wait.hpp>
#include <cppcoro/task.hpp>
#include <fmt/format.h>

#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/inner/utilities/logging.h>
#include <cradle/plugins/pool/aws/aws_credentials.h>
#include <cradle/plugins/pool/aws/aws_pool.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>
#include <cradle/plugins/pool/aws/cas_checked_ac.h>
#include <cradle/plugins/pool/aws/client_identity.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>

namespace cradle {

namespace {

// The built-in defaults of the optional keys.
constexpr std::size_t default_input_size_boundary{1024};
constexpr std::size_t default_staleness_window_s{300};
constexpr std::size_t default_offline_window_h{72};
constexpr std::size_t default_resync_bound_s{120};
constexpr std::size_t default_receive_wait_s{20};
constexpr std::size_t default_reconcile_interval_s{900};
constexpr std::size_t default_reconcile_batch_max{100};
constexpr std::size_t default_record_grace_period_s{60};

// The limits of the validated keys.
constexpr std::size_t min_receive_wait_s{1};
constexpr std::size_t max_receive_wait_s{20};
constexpr std::size_t min_inflight_stale_after_h{13};

// All settings that the dispatcher reads from the config.
struct registration_values
{
    std::string name;
    std::string region;
    std::string cas_resource;
    std::string ac_resource;
    std::string mutable_resource;
    std::string dispatch_resource;
    std::string endpoint_override;
    std::string status_queue_prefix;
    std::string status_channel_name;
    std::optional<std::string> mirror_store;
    aws_credential_settings credentials;
    std::unique_ptr<client_identity_provider_intf> identity;
    status_sync_settings sync;
    aws_pool_settings pool;
};

// Reads a necessary string key. Throws config_error when the key is absent,
// when the value is not a string, or when the value is empty.
std::string
read_nonempty_string(service_config const& config, std::string const& key)
{
    auto value{config.get_mandatory_string(key)};
    if (value.empty())
    {
        throw config_error{
            fmt::format("config \"{}\" must not be empty", key)};
    }
    return value;
}

// Reads the settings of the status sync component. The local status mirror
// also uses the staleness window. No key sets retry_backoff_cap or
// catch_up_receive_wait, thus they keep their default values.
status_sync_settings
read_sync_settings(service_config const& config)
{
    status_sync_settings values;
    values.staleness_window
        = std::chrono::seconds{config.get_number_or_default(
            aws_pool_config_keys::STALENESS_WINDOW_S,
            default_staleness_window_s)};
    values.offline_window = std::chrono::hours{config.get_number_or_default(
        aws_pool_config_keys::OFFLINE_WINDOW_H, default_offline_window_h)};
    values.resync_bound = std::chrono::seconds{config.get_number_or_default(
        aws_pool_config_keys::RESYNC_BOUND_S, default_resync_bound_s)};
    auto const receive_wait_s{config.get_number_or_default(
        aws_pool_config_keys::RECEIVE_WAIT_S, default_receive_wait_s)};
    if (receive_wait_s < min_receive_wait_s
        || receive_wait_s > max_receive_wait_s)
    {
        throw config_error{fmt::format(
            "config \"{}\" is {}; the value must be in the range {} to {}",
            aws_pool_config_keys::RECEIVE_WAIT_S,
            receive_wait_s,
            min_receive_wait_s,
            max_receive_wait_s)};
    }
    values.receive_wait = std::chrono::seconds{receive_wait_s};
    values.reconcile_interval
        = std::chrono::seconds{config.get_number_or_default(
            aws_pool_config_keys::RECONCILE_INTERVAL_S,
            default_reconcile_interval_s)};
    values.reconcile_batch_max = config.get_number_or_default(
        aws_pool_config_keys::RECONCILE_BATCH_MAX,
        default_reconcile_batch_max);
    return values;
}

aws_pool_settings
read_pool_settings(service_config const& config)
{
    aws_pool_settings settings;
    settings.input_size_boundary = config.get_number_or_default(
        pool_config_keys::INPUT_SIZE_BOUNDARY, default_input_size_boundary);
    settings.record_grace_period
        = std::chrono::seconds{config.get_number_or_default(
            aws_pool_config_keys::RECORD_GRACE_PERIOD_S,
            default_record_grace_period_s)};
    if (auto const stale_after_h{config.get_optional_number(
            aws_pool_config_keys::INFLIGHT_STALE_AFTER_H)})
    {
        if (*stale_after_h < min_inflight_stale_after_h)
        {
            throw config_error{fmt::format(
                "config \"{}\" is {}; the value must be {} or more",
                aws_pool_config_keys::INFLIGHT_STALE_AFTER_H,
                *stale_after_h,
                min_inflight_stale_after_h)};
        }
        settings.inflight_stale_after = std::chrono::hours{*stale_after_h};
    }
    return settings;
}

// Reads and validates all settings. This function calls no factory of a
// remote component.
registration_values
read_registration_values(service_config const& config)
{
    registration_values values;
    values.name = read_nonempty_string(config, pool_config_keys::NAME);
    values.region = read_nonempty_string(config, aws_pool_config_keys::REGION);
    values.cas_resource
        = read_nonempty_string(config, aws_pool_config_keys::CAS_RESOURCE);
    values.ac_resource
        = read_nonempty_string(config, aws_pool_config_keys::AC_RESOURCE);
    values.mutable_resource
        = read_nonempty_string(config, aws_pool_config_keys::MUTABLE_RESOURCE);
    values.dispatch_resource = read_nonempty_string(
        config, aws_pool_config_keys::DISPATCH_RESOURCE);
    values.endpoint_override = config.get_string_or_default(
        aws_pool_config_keys::ENDPOINT_OVERRIDE, std::string{});
    values.status_queue_prefix = read_nonempty_string(
        config, aws_pool_config_keys::STATUS_QUEUE_PREFIX);
    values.mirror_store
        = config.get_optional_string(aws_pool_config_keys::MIRROR_STORE);
    values.credentials = read_aws_credential_settings(config);
    values.identity = make_configured_client_identity_provider(config);
    values.status_channel_name = make_status_channel_name(
        values.status_queue_prefix, values.identity->client_id());
    values.sync = read_sync_settings(config);
    values.pool = read_pool_settings(config);
    return values;
}

remote_storage_config
make_storage_config(
    registration_values const& values,
    std::string store_name,
    std::string resource_id)
{
    remote_storage_config config;
    config.store_name = std::move(store_name);
    config.region = values.region;
    config.resource_id = std::move(resource_id);
    config.endpoint_override = values.endpoint_override;
    config.credentials = values.credentials;
    return config;
}

dispatch_config
make_dispatch_config(registration_values const& values)
{
    dispatch_config config;
    config.dispatch_name = values.name + "/dispatch";
    config.region = values.region;
    config.resource_id = values.dispatch_resource;
    config.endpoint_override = values.endpoint_override;
    config.credentials = values.credentials;
    return config;
}

// Returns the durable mutable store that keeps the persisted state of the
// mirror. When name has a value, returns the store with that name on
// resources, or throws config_error when there is no such store. When name
// is empty, returns the default mutable store of resources, or nullptr when
// there is no default store.
mutable_store_intf*
resolve_mirror_store(
    inner_resources& resources, std::optional<std::string> const& name)
{
    if (name)
    {
        try
        {
            return &resources.mutable_store(*name);
        }
        catch (std::logic_error const&)
        {
            throw config_error{fmt::format(
                "config \"{}\" names the mutable store \"{}\", but no "
                "mutable store with that name is registered",
                aws_pool_config_keys::MIRROR_STORE,
                *name)};
        }
    }
    try
    {
        return &resources.mutable_store();
    }
    catch (std::logic_error const&)
    {
        return nullptr;
    }
}

// Throws std::logic_error when a factory gave a null value.
template<typename T>
std::unique_ptr<T>
require_component(std::unique_ptr<T> component, char const* what)
{
    if (!component)
    {
        throw std::logic_error{fmt::format(
            "the AWS pool factory for the {} gave no value", what)};
    }
    return component;
}

// The pool that the dispatcher registers. It owns the components of an
// aws_pool and the aws_pool, and gives each call to the aws_pool. It also
// owns the status channel and the status sync component, when they are
// there.
//
// The destructor stops the status sync component first. Then the members
// are destroyed in the opposite order of their declaration. Thus, the pool
// is destroyed first, the sync component is destroyed before the mirror
// and the channel, the mirror is destroyed before the persistence, the
// clock, and the job store, and the dispatch is destroyed before the job
// store.
class owning_aws_pool : public pool_intf, public pool_job_status_view_intf
{
 public:
    // channel can be null. Then the pool has no status sync component.
    // The status sync component looks up a lost record in ac. The pool
    // does not own ac; the caller must keep it valid for the life of the
    // pool.
    // mirror_store is the durable store for the persisted state of the
    // mirror. The pool does not own it. When mirror_store is null, the pool
    // makes and owns a memory store, and logs a warning, because the state
    // is then not durable.
    owning_aws_pool(
        std::unique_ptr<client_identity_provider_intf> identity,
        std::unique_ptr<authoritative_job_store_intf> jobs,
        std::unique_ptr<status_channel_intf> channel,
        std::unique_ptr<job_dispatch_intf> dispatch,
        std::unique_ptr<clock_intf> clock,
        ac_intf& ac,
        status_sync_settings const& sync_settings,
        std::string const& pool_name,
        mutable_store_intf* mirror_store)
        : identity_{std::move(identity)},
          jobs_{std::move(jobs)},
          channel_{std::move(channel)},
          dispatch_{std::move(dispatch)},
          clock_{std::move(clock)},
          owned_mirror_store_{
              mirror_store != nullptr
                  ? nullptr
                  : make_memory_mutable_store(pool_name + "/mirror_state")},
          persistence_{std::make_unique<tracked_job_store>(
              mirror_store != nullptr ? *mirror_store : *owned_mirror_store_,
              pool_name)},
          mirror_{std::make_unique<local_status_mirror>(
              pool_name + "/mirror",
              *persistence_,
              *jobs_,
              sync_settings.staleness_window,
              *clock_)}
    {
        if (owned_mirror_store_)
        {
            ensure_logger("aws_pool")
                ->warn(
                    "pool {}: no mutable store is registered for the mirror "
                    "state; the state is not durable",
                    pool_name);
        }
        if (channel_)
        {
            sync_ = std::make_unique<status_sync>(
                *mirror_,
                *channel_,
                *jobs_,
                ac,
                *persistence_,
                *clock_,
                sync_settings);
        }
    }

    // Stops the status sync component before the members are destroyed.
    ~owning_aws_pool() override
    {
        if (sync_)
        {
            cppcoro::sync_wait(sync_->shutdown());
        }
    }

    owning_aws_pool(owning_aws_pool const&) = delete;
    owning_aws_pool&
    operator=(owning_aws_pool const&)
        = delete;

    // Starts the status sync component, if there is one.
    void
    start_sync()
    {
        if (sync_)
        {
            sync_->start();
        }
    }

    // Returns the status sync component, or nullptr when there is none.
    status_sync*
    sync()
    {
        return sync_.get();
    }

    // Makes the aws_pool on the owned components, through make_aws_pool.
    void
    make_pool(
        std::string name,
        cas_intf& cas,
        ac_intf& ac,
        aws_pool_settings settings)
    {
        pool_ = make_aws_pool(
            std::move(name),
            cas,
            ac,
            *mirror_,
            *jobs_,
            *dispatch_,
            *identity_,
            std::move(settings));
        view_ = dynamic_cast<pool_job_status_view_intf const*>(pool_.get());
        if (view_ == nullptr)
        {
            throw std::logic_error{
                "make_aws_pool gave a pool with no job status view"};
        }
    }

    std::string const&
    name() const override
    {
        return pool_->name();
    }

    cas_intf&
    cas() override
    {
        return pool_->cas();
    }

    ac_intf&
    ac() override
    {
        return pool_->ac();
    }

    mutable_store_intf&
    mutable_store() override
    {
        return pool_->mutable_store();
    }

    cppcoro::task<job_id>
    submit(job_spec spec) override
    {
        return pool_->submit(std::move(spec));
    }

    cppcoro::task<void>
    cancel(job_id id) override
    {
        return pool_->cancel(std::move(id));
    }

    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override
    {
        return view_->find_job_status(key);
    }

 private:
    std::unique_ptr<client_identity_provider_intf> identity_;
    std::unique_ptr<authoritative_job_store_intf> jobs_;
    std::unique_ptr<status_channel_intf> channel_;
    std::unique_ptr<job_dispatch_intf> dispatch_;
    std::unique_ptr<clock_intf> clock_;
    // The memory store for the mirror state when no durable store is
    // registered. Otherwise null.
    std::unique_ptr<mutable_store_intf> owned_mirror_store_;
    std::unique_ptr<tracked_job_store> persistence_;
    std::unique_ptr<local_status_mirror> mirror_;
    std::unique_ptr<status_sync> sync_;
    std::unique_ptr<pool_intf> pool_;
    // The job status view of pool_. pool_ owns the object.
    pool_job_status_view_intf const* view_{nullptr};
};

} // namespace

void
register_aws_pool_from_config(inner_resources& resources)
{
    aws_pool_factories factories;
    factories.make_status_channel = &make_aws_status_channel;
    register_aws_pool_from_config(resources, factories);
}

void
register_aws_pool_from_config(
    inner_resources& resources, aws_pool_factories const& factories)
{
    auto const& config{resources.config()};

    auto const factory{config.get_optional_string(pool_config_keys::FACTORY)};
    if (!factory || *factory != aws_pool_config_values::AWS_POOL)
    {
        return;
    }

    // Step 1: read and validate all settings before a factory call. This
    // step also resolves the store of the mirror state, so that an absent
    // store stops the registration before a factory call.
    auto values{read_registration_values(config)};
    if (factories.adjust_sync_settings)
    {
        factories.adjust_sync_settings(values.sync);
    }
    auto const& name{values.name};
    auto* const mirror_store{
        resolve_mirror_store(resources, values.mirror_store)};

    // Step 2: the remote CAS and the remote action cache. The resources own
    // them. The pool refers to them. A cas_checked_ac contains the remote
    // action cache, thus an association with no CAS content is a miss. The
    // resources, the pool, and the status sync component all use this
    // checked action cache.
    auto cas_owner{require_component(
        factories.make_cas(
            make_storage_config(values, name + "/cas", values.cas_resource)),
        "CAS")};
    auto& cas{*cas_owner};
    resources.set_cas_store(std::move(cas_owner));
    auto ac_owner{std::make_unique<cas_checked_ac>(
        require_component(
            factories.make_ac(
                make_storage_config(values, name + "/ac", values.ac_resource)),
            "action cache"),
        cas)};
    auto& ac{*ac_owner};
    resources.set_ac_store(std::move(ac_owner));

    // Step 3: the authoritative job store, the status channel, and the
    // dispatch.
    auto jobs{require_component(
        factories.make_job_store(
            make_storage_config(
                values, name + "/jobs", values.mutable_resource),
            aws_job_store_settings{}),
        "job store")};
    std::unique_ptr<status_channel_intf> channel;
    if (factories.make_status_channel)
    {
        channel = require_component(
            factories.make_status_channel(
                make_storage_config(
                    values,
                    name + "/status_channel",
                    values.status_channel_name),
                values.status_channel_name),
            "status channel");
    }
    auto dispatch{require_component(
        factories.make_dispatch(make_dispatch_config(values)), "dispatch")};

    // Step 4: the clock, the persistence, the local status mirror, and the
    // status sync component. The owning pool makes the persistence on the
    // store that step 1 resolved. It makes the mirror and the sync
    // component on the owned job store, channel, and clock. The sync
    // component also uses the action cache of step 2.
    auto clock{require_component(factories.make_clock(), "clock")};

    // Step 5: the pool, which owns the components.
    auto pool{std::make_unique<owning_aws_pool>(
        std::move(values.identity),
        std::move(jobs),
        std::move(channel),
        std::move(dispatch),
        std::move(clock),
        ac,
        values.sync,
        name,
        mirror_store)};
    pool->make_pool(name, cas, ac, std::move(values.pool));
    auto& registered{*pool};
    resources.set_pool(std::move(pool), true);

    // Step 6: start the status sync component. The resources own the pool
    // now, and the pool stops the component before it is destroyed.
    registered.start_sync();
}

status_sync*
find_aws_status_sync(pool_intf& pool)
{
    auto* const owner{dynamic_cast<owning_aws_pool*>(&pool)};
    return owner != nullptr ? owner->sync() : nullptr;
}

} // namespace cradle
