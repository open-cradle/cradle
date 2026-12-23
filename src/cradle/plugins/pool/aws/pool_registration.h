#ifndef CRADLE_PLUGINS_POOL_AWS_POOL_REGISTRATION_H
#define CRADLE_PLUGINS_POOL_AWS_POOL_REGISTRATION_H

#include <functional>
#include <memory>
#include <string>

#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_part2_stubs.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>
#include <cradle/plugins/pool/aws/remote_storage.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>
#include <cradle/plugins/pool/aws/status_sync.h>

namespace cradle {

class ac_intf;
class cas_intf;
class inner_resources;
class pool_intf;
class status_sync;

// The factories through which the registration dispatcher makes the
// components of an AWS pool. By default, each member calls the factory of
// the remote adapters, or the factory of the production clock. The
// exception is make_status_channel, which is empty by default. A test can
// replace a member with a factory that makes a fake. The dispatcher calls
// the members in this order: make_cas, make_ac, make_job_store,
// make_status_channel, make_dispatch, make_clock. Each member that the
// dispatcher calls must give a value that is not null.
struct aws_pool_factories
{
    std::function<std::unique_ptr<cas_intf>(remote_storage_config)> make_cas{
        &make_aws_cas_store};

    std::function<std::unique_ptr<ac_intf>(remote_storage_config)> make_ac{
        &make_aws_ac_store};

    std::function<std::unique_ptr<authoritative_job_store_intf>(
        remote_storage_config, aws_job_store_settings)>
        make_job_store{&make_aws_job_store};

    // Makes the status channel of the client. The second argument is the
    // channel name from make_status_channel_name. When this member is
    // empty, the dispatcher makes no status channel and no status sync
    // component. Then only a test can change the mirror, through
    // local_status_mirror::apply. This empty form is temporary: it lets a
    // test that has no fake channel build the pool. The form of
    // register_aws_pool_from_config with no factories always sets this
    // member to make_aws_status_channel.
    std::function<std::unique_ptr<status_channel_intf>(
        remote_storage_config, std::string)>
        make_status_channel;

    std::function<std::unique_ptr<job_dispatch_intf>(dispatch_config)>
        make_dispatch{&make_aws_dispatch};

    // Makes the clock of the local status mirror and of the status sync
    // component. A test can supply a manual clock.
    std::function<std::unique_ptr<clock_intf>()> make_clock{
        &make_steady_clock};

    // Changes the settings of the status sync component after the
    // dispatcher read them from the config, and before it makes the local
    // status mirror and the status sync component. When this member is
    // empty, the dispatcher uses the settings from the config with no
    // change. A test can use this member to set a value that no config key
    // sets, for example catch_up_receive_wait. The status sync component
    // validates the changed settings.
    std::function<void(status_sync_settings&)> adjust_sync_settings;
};

// When pool/factory is aws_pool_config_values::AWS_POOL, builds the AWS pool
// and its components, and registers the pool on resources as the default
// pool. The steps are:
// 1. Read and validate all settings, and make the status channel name.
//    When factories.adjust_sync_settings is set, call it on the settings
//    of the status sync component.
//    Resolve the store for the persisted state of the mirror on resources:
//    the store that aws/mirror_store names, or else the default mutable
//    store. This step calls no factory.
// 2. Make the remote CAS and the remote action cache. Put the remote action
//    cache in a cas_checked_ac on the CAS. Register the CAS and the checked
//    action cache on resources.
// 3. Make the authoritative job store, the status channel, and the
//    dispatch.
// 4. Make the clock, the tracked_job_store on the resolved store, the
//    local status mirror, and the status sync component. The status sync
//    component uses the action cache of step 2.
// 5. Make the pool with make_aws_pool, and register it.
// 6. Start the status sync component.
// The registered pool owns the components. Before the pool destroys them,
// it stops the status sync component.
// The store that aws/mirror_store names must be registered before this
// call, and it must be durable in production. When the key is absent and
// resources have no mutable store, the pool keeps the mirror state in a
// memory store that it owns, and logs a warning.
// When pool/factory is absent or names a different backend, this function
// does nothing. Throws config_error when a necessary key is absent, when a
// value is not valid, or when aws/mirror_store names a store that is not
// registered. No key holds a credential, thus this function reads
// no credential from the config.
void
register_aws_pool_from_config(inner_resources& resources);

// Does the same as the function above, but makes the remote components
// through factories. A test uses this form to build the pool on fakes.
// When factories.make_status_channel is empty, steps 3, 4, and 6 make and
// start no status channel and no status sync component.
void
register_aws_pool_from_config(
    inner_resources& resources, aws_pool_factories const& factories);

// Returns the status sync component of a pool that
// register_aws_pool_from_config registered. Returns nullptr when pool is
// not such a pool, or when the pool has no status sync component. The pool
// owns the result. A test can use the result to examine the state, or to
// stop the component.
status_sync*
find_aws_status_sync(pool_intf& pool);

} // namespace cradle

#endif
