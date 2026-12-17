#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_CREDENTIALS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_CREDENTIALS_H

#include <cstdint>
#include <string>

namespace cradle {

class service_config;

// The source from which the client gets its AWS credentials. The service
// config selects the source only. It holds no secret.
enum class aws_credential_source : std::uint8_t
{
    // Config value "default": the standard credential chain of the SDK.
    default_chain = 0,
    // Config value "profile": a named credential profile.
    profile = 1
};

// The credential-source settings of the client. These settings hold no
// secret.
struct aws_credential_settings
{
    aws_credential_source source{aws_credential_source::default_chain};

    // The name of the profile. This is a name, not a secret. It is
    // necessary when source is profile. When source is default_chain, the
    // value is the configured name, or empty when the key is absent.
    std::string profile;
};

// Reads aws/credential_source and aws/credential_profile from the service
// config. When aws/credential_source is absent, the source is default_chain.
// Throws config_error when the source value is not "default" or "profile",
// when a value is not a string, or when the source is "profile" and the
// profile name is absent or empty. The reader does not read a secret.
aws_credential_settings
read_aws_credential_settings(service_config const& config);

} // namespace cradle

#endif
