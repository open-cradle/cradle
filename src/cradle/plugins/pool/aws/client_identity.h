#ifndef CRADLE_PLUGINS_POOL_AWS_CLIENT_IDENTITY_H
#define CRADLE_PLUGINS_POOL_AWS_CLIENT_IDENTITY_H

#include <cstddef>
#include <memory>
#include <string>

namespace cradle {

class service_config;

// Supplies the stable identity of this client. The value stays the same
// across restarts of the client. The value holds no secret.
class client_identity_provider_intf
{
 public:
    virtual ~client_identity_provider_intf() = default;

    // Returns the stable client id. Valid characters: A-Z, a-z, 0-9, "_",
    // and "-".
    virtual std::string const&
    client_id() const
        = 0;

    // Returns the short name of the source of the id, for logs. An example
    // is "configured".
    virtual std::string const&
    source_name() const
        = 0;
};

// Makes a provider that reads the client id from the aws/client_id key of
// the service config. The source name of the provider is "configured".
// Throws config_error when the key is absent, when the value is not a
// string, when the value is empty, or when the value has a character that
// is not valid.
std::unique_ptr<client_identity_provider_intf>
make_configured_client_identity_provider(service_config const& config);

// The maximum length of a status channel name, in characters. This is the
// name limit of the queue service of the AWS side.
inline constexpr std::size_t status_channel_name_limit{80};

// Returns the name of the status channel of a client: prefix, then
// client_id. All clients of one deployment must use the same prefix,
// because the AWS side makes the name of each channel with the same rule.
// Throws config_error when the name has more than
// status_channel_name_limit characters.
std::string
make_status_channel_name(
    std::string const& prefix, std::string const& client_id);

} // namespace cradle

#endif
