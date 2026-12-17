#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_POOL_CONFIG_KEYS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_POOL_CONFIG_KEYS_H

#include <string>

namespace cradle {

// The config keys of the AWS pool library. CRADLE names the keys. The
// deployment supplies the values. No key holds a secret. The pool/* keys
// belong to the inner library, thus this struct does not declare them.
struct aws_pool_config_keys
{
    // The selected credential source: "default" or "profile". Optional. When
    // absent, the source is "default".
    inline static std::string const CREDENTIAL_SOURCE{"aws/credential_source"};

    // The name of the credential profile. This is a name, not a secret. It
    // is necessary when the credential source is "profile".
    inline static std::string const CREDENTIAL_PROFILE{
        "aws/credential_profile"};

    // The stable identity of this client. Valid characters: A-Z, a-z, 0-9,
    // "_", and "-".
    inline static std::string const CLIENT_ID{"aws/client_id"};
};

} // namespace cradle

#endif
