#include <cradle/plugins/pool/aws/client_identity.h>

#include <memory>
#include <string>
#include <utility>

#include <fmt/format.h>

#include <cradle/inner/service/config.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>

namespace cradle {

namespace {

// True if c is a valid character of a client id: A-Z, a-z, 0-9, "_", or
// "-". The test does not use the locale.
bool
is_valid_client_id_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
           || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// Throws config_error when id is empty or has a character that is not valid.
void
validate_client_id(std::string const& id)
{
    if (id.empty())
    {
        throw config_error{fmt::format(
            "config \"{}\" must not be empty",
            aws_pool_config_keys::CLIENT_ID)};
    }
    for (char const c : id)
    {
        if (!is_valid_client_id_char(c))
        {
            throw config_error{fmt::format(
                "config \"{}\" has a character that is not valid; the valid "
                "characters are A-Z, a-z, 0-9, \"_\", and \"-\"",
                aws_pool_config_keys::CLIENT_ID)};
        }
    }
}

// The provider that holds a client id from the service config.
class configured_client_identity_provider
    : public client_identity_provider_intf
{
 public:
    explicit configured_client_identity_provider(std::string client_id)
        : client_id_{std::move(client_id)}
    {
    }

    std::string const&
    client_id() const override
    {
        return client_id_;
    }

    std::string const&
    source_name() const override
    {
        return source_name_;
    }

 private:
    std::string client_id_;
    std::string source_name_{"configured"};
};

} // namespace

std::unique_ptr<client_identity_provider_intf>
make_configured_client_identity_provider(service_config const& config)
{
    // get_mandatory_string throws config_error when the key is absent or the
    // value is not a string.
    auto client_id{
        config.get_mandatory_string(aws_pool_config_keys::CLIENT_ID)};
    validate_client_id(client_id);
    return std::make_unique<configured_client_identity_provider>(
        std::move(client_id));
}

std::string
make_status_channel_name(
    std::string const& prefix, std::string const& client_id)
{
    auto name{prefix + client_id};
    if (name.size() > status_channel_name_limit)
    {
        throw config_error{fmt::format(
            "the status channel name from config \"{}\" and config \"{}\" "
            "has {} characters; the maximum is {}",
            aws_pool_config_keys::STATUS_QUEUE_PREFIX,
            aws_pool_config_keys::CLIENT_ID,
            name.size(),
            status_channel_name_limit)};
    }
    return name;
}

} // namespace cradle
