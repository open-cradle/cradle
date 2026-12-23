#include <cradle/plugins/pool/aws/aws_credentials.h>

#include <string>

#include <fmt/format.h>

#include <cradle/inner/service/config.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>

namespace cradle {

namespace {

// The config values of aws/credential_source.
std::string const credential_source_default{"default"};
std::string const credential_source_profile{"profile"};

} // namespace

aws_credential_settings
read_aws_credential_settings(service_config const& config)
{
    aws_credential_settings settings;
    // The get_* calls throw config_error when a value is not a string.
    auto const source{config.get_string_or_default(
        aws_pool_config_keys::CREDENTIAL_SOURCE, credential_source_default)};
    settings.profile = config.get_string_or_default(
        aws_pool_config_keys::CREDENTIAL_PROFILE, std::string{});
    if (source == credential_source_default)
    {
        settings.source = aws_credential_source::default_chain;
    }
    else if (source == credential_source_profile)
    {
        settings.source = aws_credential_source::profile;
        if (settings.profile.empty())
        {
            throw config_error{fmt::format(
                "config \"{}\" is necessary when config \"{}\" is \"{}\"",
                aws_pool_config_keys::CREDENTIAL_PROFILE,
                aws_pool_config_keys::CREDENTIAL_SOURCE,
                credential_source_profile)};
        }
    }
    else
    {
        throw config_error{fmt::format(
            "config \"{}\" has the unknown value \"{}\"; the known values "
            "are \"{}\" and \"{}\"",
            aws_pool_config_keys::CREDENTIAL_SOURCE,
            source,
            credential_source_default,
            credential_source_profile)};
    }
    return settings;
}

} // namespace cradle
