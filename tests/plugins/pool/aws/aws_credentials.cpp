#include <cradle/plugins/pool/aws/aws_credentials.h>

#include <cstddef>
#include <string>

#include <catch2/catch.hpp>

#include <cradle/inner/service/config.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][credential_source]";

// A value that looks like a secret. The service config of a test holds it
// under keys that the reader does not know. The reader must not copy it into
// the settings.
std::string const secret_like_value{"wJalrXUtnFEMI-K7MDENG-SECRET"};

// Makes a config that holds secret-like values under keys that are not
// credential-source keys, plus the given entries.
service_config
make_config(service_config_map entries)
{
    entries["aws/secret_access_key"] = secret_like_value;
    entries["aws/session_token"] = secret_like_value;
    return service_config{entries};
}

// Checks that no field of settings holds the secret-like value. The
// structured binding has exactly two names, thus this function does not
// compile when the settings struct gets a third field. A new field then
// needs a new check here.
void
check_no_secret(aws_credential_settings const& settings)
{
    auto const& [source, profile] = settings;
    (void) source;
    REQUIRE(profile.find(secret_like_value) == std::string::npos);
}

} // namespace

TEST_CASE("credential source: an absent source selects the default chain", tag)
{
    auto const settings{read_aws_credential_settings(make_config({}))};

    REQUIRE(settings.source == aws_credential_source::default_chain);
    REQUIRE(settings.profile.empty());
    check_no_secret(settings);
}

TEST_CASE("credential source: \"default\" selects the default chain", tag)
{
    auto const settings{read_aws_credential_settings(make_config(
        {{aws_pool_config_keys::CREDENTIAL_SOURCE, std::string{"default"}}}))};

    REQUIRE(settings.source == aws_credential_source::default_chain);
    REQUIRE(settings.profile.empty());
    check_no_secret(settings);
}

TEST_CASE("credential source: \"profile\" selects the named profile", tag)
{
    auto const settings{read_aws_credential_settings(make_config(
        {{aws_pool_config_keys::CREDENTIAL_SOURCE, std::string{"profile"}},
         {aws_pool_config_keys::CREDENTIAL_PROFILE,
          std::string{"workstation-dev"}}}))};

    REQUIRE(settings.source == aws_credential_source::profile);
    REQUIRE(settings.profile == "workstation-dev");
    check_no_secret(settings);
}

TEST_CASE("credential source: an unknown source throws config_error", tag)
{
    // The source "static" would hold keys in the config. It is not a known
    // source. A value that differs only in case is not known either.
    auto const value = GENERATE(
        std::string{"static"},
        std::string{"Default"},
        std::string{"PROFILE"},
        std::string{""},
        std::string{"default "});

    REQUIRE_THROWS_AS(
        read_aws_credential_settings(make_config(
            {{aws_pool_config_keys::CREDENTIAL_SOURCE, value},
             {aws_pool_config_keys::CREDENTIAL_PROFILE,
              std::string{"workstation-dev"}}})),
        config_error);
}

TEST_CASE(
    "credential source: \"profile\" without a profile name throws "
    "config_error",
    tag)
{
    SECTION("the profile key is absent")
    {
        REQUIRE_THROWS_AS(
            read_aws_credential_settings(make_config(
                {{aws_pool_config_keys::CREDENTIAL_SOURCE,
                  std::string{"profile"}}})),
            config_error);
    }
    SECTION("the profile name is empty")
    {
        REQUIRE_THROWS_AS(
            read_aws_credential_settings(make_config(
                {{aws_pool_config_keys::CREDENTIAL_SOURCE,
                  std::string{"profile"}},
                 {aws_pool_config_keys::CREDENTIAL_PROFILE, std::string{}}})),
            config_error);
    }
}

TEST_CASE("credential source: a value that is not a string throws", tag)
{
    SECTION("the source is a number")
    {
        REQUIRE_THROWS_AS(
            read_aws_credential_settings(make_config(
                {{aws_pool_config_keys::CREDENTIAL_SOURCE, std::size_t{1}}})),
            config_error);
    }
    SECTION("the profile name is a bool")
    {
        REQUIRE_THROWS_AS(
            read_aws_credential_settings(make_config(
                {{aws_pool_config_keys::CREDENTIAL_SOURCE,
                  std::string{"profile"}},
                 {aws_pool_config_keys::CREDENTIAL_PROFILE, true}})),
            config_error);
    }
}
