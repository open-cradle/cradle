#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_PART2_STUBS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_PART2_STUBS_H

// PLACEHOLDER. This header declares the types and the factory of the remote
// adapters that are not yet in this build. When the remote adapters arrive,
// they define these declarations in their own headers, and this header and
// aws_part2_stubs.cpp are removed.

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>

#include <cradle/plugins/pool/aws/aws_credentials.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>

namespace cradle {

// The settings of the AWS job store adapter. This placeholder has the
// fields of the planned adapter type.
struct aws_job_store_settings
{
    // The retention of terminal records and of the run items.
    std::chrono::hours record_retention{96};
    // The maximum number of retries of a detach_tracker race loop.
    std::size_t detach_retry_max{5};
    // The limit of the plain key form. Longer keys use a hashed form.
    std::size_t max_plain_key_bytes{1024};
};

// The dispatch parameters. They hold no secret. This placeholder has the
// fields of the planned adapter type.
struct dispatch_config
{
    // The name that the dispatch instance gives from name().
    std::string dispatch_name;
    // The identifier of the deployment region.
    std::string region;
    // The identifier of the dispatch queue.
    std::string resource_id;
    // The object store and the key prefix of the envelope archive.
    std::string envelope_resource_id;
    std::string envelope_prefix{"envelopes/"};
    // The largest envelope that the message body holds directly.
    std::size_t inline_threshold_bytes{200 * 1024};
    // An optional endpoint override, for a local test or an emulator.
    std::string endpoint_override;
    // The selected credential source. This is not a secret.
    aws_credential_settings credentials;
};

// Makes the AWS dispatch. A build without the remote adapters throws
// config_error.
std::unique_ptr<job_dispatch_intf>
make_aws_dispatch(dispatch_config config);

} // namespace cradle

#endif
