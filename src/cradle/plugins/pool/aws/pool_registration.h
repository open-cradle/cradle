#ifndef CRADLE_PLUGINS_POOL_AWS_POOL_REGISTRATION_H
#define CRADLE_PLUGINS_POOL_AWS_POOL_REGISTRATION_H

#include <functional>
#include <memory>

#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_part2_stubs.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>
#include <cradle/plugins/pool/aws/remote_storage.h>

namespace cradle {

class ac_intf;
class cas_intf;
class inner_resources;

// The factories through which the registration dispatcher makes the
// components of an AWS pool. By default, each member calls the factory of
// the remote adapters, or the factory of the production clock. A test can
// replace a member with a factory that makes a fake. The dispatcher calls
// the members in this order: make_cas, make_ac, make_job_store,
// make_dispatch, make_clock. Each member must give a value that is not
// null.
struct aws_pool_factories
{
    std::function<std::unique_ptr<cas_intf>(remote_storage_config)> make_cas{
        &make_aws_cas_store};

    std::function<std::unique_ptr<ac_intf>(remote_storage_config)> make_ac{
        &make_aws_ac_store};

    std::function<std::unique_ptr<authoritative_job_store_intf>(
        remote_storage_config, aws_job_store_settings)>
        make_job_store{&make_aws_job_store};

    std::function<std::unique_ptr<job_dispatch_intf>(dispatch_config)>
        make_dispatch{&make_aws_dispatch};

    // Makes the clock of the local status mirror. A test can supply a
    // manual clock.
    std::function<std::unique_ptr<clock_intf>()> make_clock{
        &make_steady_clock};
};

// When pool/factory is aws_pool_config_values::AWS_POOL, builds the AWS pool
// and its components, and registers the pool on resources as the default
// pool. The steps are:
// 1. Read and validate all settings. This step calls no factory.
// 2. Make the remote CAS and the remote action cache, and register them on
//    resources.
// 3. Make the authoritative job store and the dispatch.
// 4. Make the clock and the local status mirror.
// 5. Make the pool with make_aws_pool, and register it.
// When pool/factory is absent or names a different backend, this function
// does nothing. Throws config_error when a necessary key is absent, or when
// a value is not valid. No key holds a credential, thus this function reads
// no credential from the config.
void
register_aws_pool_from_config(inner_resources& resources);

// Does the same as the function above, but makes the remote components
// through factories. A test uses this form to build the pool on fakes.
void
register_aws_pool_from_config(
    inner_resources& resources, aws_pool_factories const& factories);

} // namespace cradle

#endif
