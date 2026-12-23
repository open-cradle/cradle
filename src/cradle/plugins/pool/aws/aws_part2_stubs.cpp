// PLACEHOLDER. This file gives a body to each factory of the remote adapters
// that are not yet in this build. Each body throws config_error. When the
// remote adapters arrive, they supply the real bodies, and this file and
// aws_part2_stubs.h are removed.

#include <cradle/plugins/pool/aws/aws_part2_stubs.h>

#include <memory>
#include <string>

#include <fmt/format.h>

#include <cradle/inner/service/config.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>
#include <cradle/plugins/pool/aws/remote_storage.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>

namespace cradle {

namespace {

[[noreturn]] void
throw_not_available(char const* factory_name)
{
    throw config_error{fmt::format(
        "{} is not available in this build: the AWS remote adapters are "
        "not part of this build",
        factory_name)};
}

} // namespace

std::unique_ptr<cas_intf>
make_aws_cas_store(remote_storage_config)
{
    throw_not_available("make_aws_cas_store");
}

std::unique_ptr<ac_intf>
make_aws_ac_store(remote_storage_config)
{
    throw_not_available("make_aws_ac_store");
}

std::unique_ptr<authoritative_job_store_intf>
make_aws_job_store(remote_storage_config, aws_job_store_settings)
{
    throw_not_available("make_aws_job_store");
}

std::unique_ptr<job_dispatch_intf>
make_aws_dispatch(dispatch_config)
{
    throw_not_available("make_aws_dispatch");
}

std::unique_ptr<status_channel_intf>
make_aws_status_channel(remote_storage_config, std::string)
{
    throw_not_available("make_aws_status_channel");
}

} // namespace cradle
