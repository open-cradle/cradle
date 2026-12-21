#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_AWS_POOL_ENV_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_AWS_POOL_ENV_H

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>

#include "test_clock.h"

namespace cradle {

class ac_intf;
class cas_intf;
class fake_dispatch;
class fake_job_store;
class local_status_mirror;
class pool_intf;
class pool_job_status_view_intf;
struct aws_pool_factories;

// The options of a fake-based AWS pool.
struct fake_aws_pool_options
{
    std::string pool_name{"aws_fake_pool"};
    std::size_t input_size_boundary{16};
    std::chrono::milliseconds start_delay{0};
    std::string client_id{"client_a"};
};

// Returns a config that selects the AWS pool, with a value for each
// necessary aws/* key. The base is the config of the inner tests. The
// config holds no credential.
service_config_map
make_fake_aws_pool_config(fake_aws_pool_options const& options);

// Returns factories that make the fakes: a memory CAS, a memory action
// cache, a fake_job_store, and a fake_dispatch. After each factory call,
// the matching pointer argument refers to the new object. The objects that
// the pointers refer to are owned by resources and by the pool.
aws_pool_factories
make_fake_aws_pool_factories(
    inner_resources& resources,
    test_clock& clock,
    std::chrono::milliseconds start_delay,
    cas_intf** cas,
    ac_intf** ac,
    fake_job_store** jobs,
    fake_dispatch** dispatch);

// An AWS pool on the fakes, built through the real registration dispatcher
// register_aws_pool_from_config and its factory seam. The fake job store
// pushes each write into the local status mirror of the pool.
class fake_aws_pool_env
{
 public:
    explicit fake_aws_pool_env(fake_aws_pool_options options = {});

    // Stops the fake dispatch before the resources are destroyed.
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

    test_clock&
    clock()
    {
        return clock_;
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

 private:
    fake_aws_pool_options options_;
    // The clock must outlive the fake dispatch, thus it comes first.
    test_clock clock_;
    std::unique_ptr<inner_resources> resources_;
    cas_intf* cas_{nullptr};
    ac_intf* ac_{nullptr};
    fake_job_store* jobs_{nullptr};
    fake_dispatch* dispatch_{nullptr};
    local_status_mirror* mirror_{nullptr};
};

} // namespace cradle

#endif
