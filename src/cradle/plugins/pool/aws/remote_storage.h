#ifndef CRADLE_PLUGINS_POOL_AWS_REMOTE_STORAGE_H
#define CRADLE_PLUGINS_POOL_AWS_REMOTE_STORAGE_H

#include <memory>
#include <string>

#include <cradle/plugins/pool/aws/aws_credentials.h>

namespace cradle {

class ac_intf;
class cas_intf;

// The connection parameters of one remote resource. These parameters hold no
// secret. CRADLE names the fields. The deployment supplies the values. This
// struct does not hold credentials: the SDK credential chain gets them from
// the selected source.
struct remote_storage_config
{
    // The instance name that the store gives from name().
    std::string store_name;

    // The identifier of the deployment region.
    std::string region;

    // The identifier of the backing resource. CRADLE does not interpret it.
    std::string resource_id;

    // An optional endpoint override, for a local test or an emulator. It is
    // empty in a normal deployment.
    std::string endpoint_override;

    // The selected credential source. This is not a secret.
    aws_credential_settings credentials;
};

// Makes a remote content-addressable store that realizes cas_intf. The store
// must satisfy the CAS contract: a miss and an error are different, and a
// read after an acknowledged write sees the write. A build without the
// remote adapters throws config_error.
std::unique_ptr<cas_intf>
make_aws_cas_store(remote_storage_config config);

// Makes a remote action cache that realizes ac_intf. A build without the
// remote adapters throws config_error.
std::unique_ptr<ac_intf>
make_aws_ac_store(remote_storage_config config);

} // namespace cradle

#endif
