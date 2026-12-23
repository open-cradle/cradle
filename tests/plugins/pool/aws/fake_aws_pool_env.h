#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_AWS_POOL_ENV_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_AWS_POOL_ENV_H

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>

#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>

#include "test_clock.h"

namespace cradle {

class ac_intf;
class cas_intf;
class fake_channel_hub;
class fake_dispatch;
class fake_job_store;
class fake_status_channel;
class fault_injecting_mutable_store;
class local_status_mirror;
class mutable_store_intf;
class pool_intf;
class pool_job_status_view_intf;
class status_sync;
struct aws_pool_factories;

// The AWS side of the fakes and the test clock, for more than one
// environment in sequence. It holds the hub of the status channels, the
// fake job store, the CAS, and the action cache. Thus, a restart test can
// destroy an environment and make a new one on the same AWS side: the
// records, the channel messages, and the results stay. Each environment
// makes its own fake dispatch on these objects.
//
// The caller must keep the backend valid for the life of each environment
// that uses it.
class fake_aws_backend
{
 public:
    fake_aws_backend();
    ~fake_aws_backend();

    fake_aws_backend(fake_aws_backend const&) = delete;
    fake_aws_backend&
    operator=(fake_aws_backend const&)
        = delete;

    test_clock&
    clock()
    {
        return clock_;
    }

    std::shared_ptr<fake_channel_hub> const&
    hub() const
    {
        return hub_;
    }

    fake_job_store&
    jobs()
    {
        return *jobs_;
    }

    cas_intf&
    cas()
    {
        return *cas_;
    }

    ac_intf&
    ac()
    {
        return *ac_;
    }

 private:
    // The clock must outlive the hub, thus it comes first.
    test_clock clock_;
    std::shared_ptr<fake_channel_hub> hub_;
    std::unique_ptr<fake_job_store> jobs_;
    std::unique_ptr<cas_intf> cas_;
    std::unique_ptr<ac_intf> ac_;
};

// The options of a fake-based AWS pool.
struct fake_aws_pool_options
{
    std::string pool_name{"aws_fake_pool"};
    std::size_t input_size_boundary{16};
    std::chrono::milliseconds start_delay{0};
    std::string client_id{"client_a"};
    // When not null, the environment registers a fault injector on this
    // store as the mutable store mirror_store_name, and sets
    // aws/mirror_store to that name. The caller must keep the store valid
    // for the life of the environment. Thus, a restart test can make a new
    // environment on the same state.
    mutable_store_intf* mirror_durable{nullptr};
    std::string mirror_store_name{"aws_mirror_durable"};
    // When it has a value, the config selects the credential source
    // "profile" with this profile name.
    std::optional<std::string> credential_profile;
    // When not null, the environment uses the clock, the hub, the job
    // store, the CAS, and the action cache of this backend, and does not
    // make its own. The caller must keep the backend valid for the life of
    // the environment.
    fake_aws_backend* backend{nullptr};
    // When true, the constructor waits until the status sync component is
    // live after its first catch-up. Thus, a later submit does not race
    // with the catch-up.
    bool wait_until_live{true};
    // When it has a value, the config sets aws/record_grace_period_s to
    // this value.
    std::optional<std::size_t> record_grace_period_s;
    // When it has a value, the config sets aws/inflight_stale_after_h to
    // this value.
    std::optional<std::size_t> inflight_stale_after_h;
};

// Returns a config that selects the AWS pool, with a value for each
// necessary aws/* key. The base is the config of the inner tests. The
// config holds no credential.
service_config_map
make_fake_aws_pool_config(fake_aws_pool_options const& options);

// Returns factories that make the fakes: a memory CAS, a memory action
// cache, a fake_job_store, a fake status channel, a fake_dispatch, and a
// clock that gives the time of clock. After each factory call, the
// matching pointer argument refers to the new object. The objects that the
// pointers refer to are owned by resources and by the pool.
//
// The factories make one fake_channel_hub with the prefix of
// make_fake_aws_pool_config. The job store sends each write to the hub
// (see fake_job_store::hub()), and make_status_channel gives a handle to
// the channel of the hub. Thus, status reaches the local status mirror
// only through the channel and the status sync component. The caller must
// keep clock valid for the life of the pool.
//
// The factories also set the catch-up receive wait of the status sync
// component to 0 s, because the test clock moves only when a test moves
// it.
//
// When backend is not null, the factories do not make a new CAS, action
// cache, job store, or hub. They give handles to the objects of backend.
// Then *jobs refers to the fake job store of backend. The fake dispatch is
// always new.
aws_pool_factories
make_fake_aws_pool_factories(
    inner_resources& resources,
    test_clock& clock,
    std::chrono::milliseconds start_delay,
    cas_intf** cas,
    ac_intf** ac,
    fake_job_store** jobs,
    fake_dispatch** dispatch,
    fake_aws_backend* backend = nullptr);

// An AWS pool on the fakes, built through the real registration dispatcher
// register_aws_pool_from_config and its factory seam. The fake job store
// sends each write to the fake status channel of each tracker. The status
// sync component of the pool applies the messages of the channel of this
// client to the local status mirror.
class fake_aws_pool_env
{
 public:
    explicit fake_aws_pool_env(fake_aws_pool_options options = {});

    // Stops the status sync component, then the fake dispatch, before the
    // resources are destroyed.
    ~fake_aws_pool_env();

    fake_aws_pool_env(fake_aws_pool_env const&) = delete;
    fake_aws_pool_env&
    operator=(fake_aws_pool_env const&)
        = delete;

    fake_aws_pool_options const&
    options() const
    {
        return options_;
    }

    // The clock of the backend, or else the own clock.
    test_clock&
    clock()
    {
        return *clock_;
    }

    inner_resources&
    resources()
    {
        return *resources_;
    }

    // The registered pool, as the resolve path sees it.
    pool_intf&
    pool();

    // The job status view of the registered pool.
    pool_job_status_view_intf const&
    status_view();

    cas_intf&
    cas()
    {
        return *cas_;
    }

    ac_intf&
    ac()
    {
        return *ac_;
    }

    fake_job_store&
    jobs()
    {
        return *jobs_;
    }

    fake_dispatch&
    dispatch()
    {
        return *dispatch_;
    }

    local_status_mirror&
    mirror()
    {
        return *mirror_;
    }

    // The fault injector on options().mirror_durable. Throws
    // std::logic_error when options().mirror_durable is null.
    fault_injecting_mutable_store&
    mirror_faults();

    // The status sync component of the pool.
    status_sync&
    sync()
    {
        return *sync_;
    }

    // The hub to which the fake job store sends each write.
    fake_channel_hub&
    hub();

    // The status channel of this client.
    fake_status_channel&
    channel();

    // Blocks until the sync component applied each message of the channel
    // of this client, and waits for the next message. Returns false when
    // the real-time limit of the channel ends first.
    bool
    wait_for_status_sync();

    // Blocks until the status sync component is live. Returns false when
    // the real-time limit ends first.
    bool
    wait_for_live();

    // Stops the status sync component through shutdown(). Does nothing
    // when the component is stopped already.
    void
    stop_sync();

 private:
    fake_aws_pool_options options_;
    // The clock must outlive the fake dispatch, thus it comes first.
    test_clock own_clock_;
    test_clock* clock_{&own_clock_};
    std::unique_ptr<inner_resources> resources_;
    cas_intf* cas_{nullptr};
    ac_intf* ac_{nullptr};
    fake_job_store* jobs_{nullptr};
    fake_dispatch* dispatch_{nullptr};
    local_status_mirror* mirror_{nullptr};
    status_sync* sync_{nullptr};
    fault_injecting_mutable_store* mirror_faults_{nullptr};
};

} // namespace cradle

#endif
