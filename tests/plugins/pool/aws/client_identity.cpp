#include <cradle/plugins/pool/aws/client_identity.h>

#include <cstddef>
#include <string>

#include <catch2/catch.hpp>

#include <cradle/inner/service/config.h>
#include <cradle/plugins/pool/aws/aws_pool_config_keys.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][client_identity]";

service_config
make_client_id_config(config_value value)
{
    return service_config{
        service_config_map{{aws_pool_config_keys::CLIENT_ID, value}}};
}

} // namespace

TEST_CASE("client identity: a valid configured id is accepted", tag)
{
    // The id uses each class of valid character: upper case, lower case,
    // digits, "_", and "-".
    auto const id = GENERATE(
        std::string{"workstation-01"},
        std::string{"A"},
        std::string{"z9"},
        std::string{"Client_ID-2026"},
        std::string{"-_-"},
        std::string{"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                    "abcdefghijklmnopqrstuvwxyz0123456789_-"});

    auto const provider{
        make_configured_client_identity_provider(make_client_id_config(id))};

    REQUIRE(provider != nullptr);
    REQUIRE(provider->client_id() == id);
    REQUIRE(provider->source_name() == "configured");
}

TEST_CASE("client identity: two providers from one config give one id", tag)
{
    // The id comes from the config only. It does not come from a random
    // value or from the time.
    auto const config{make_client_id_config(std::string{"stable-client"})};
    auto const first{make_configured_client_identity_provider(config)};
    auto const second{make_configured_client_identity_provider(config)};

    REQUIRE(first->client_id() == "stable-client");
    REQUIRE(second->client_id() == first->client_id());
}

TEST_CASE("client identity: a missing id throws config_error", tag)
{
    service_config const config{service_config_map{}};

    REQUIRE_THROWS_AS(
        make_configured_client_identity_provider(config), config_error);
}

TEST_CASE("client identity: an empty id throws config_error", tag)
{
    REQUIRE_THROWS_AS(
        make_configured_client_identity_provider(
            make_client_id_config(std::string{})),
        config_error);
}

TEST_CASE("client identity: an id with an invalid character throws", tag)
{
    // Each id has one character that is not A-Z, a-z, 0-9, "_", or "-".
    // The position of that character changes, thus a check of only the
    // first or the last character fails this test.
    auto const id = GENERATE(
        std::string{"client 01"},
        std::string{"client/01"},
        std::string{"client.01"},
        std::string{"client:01"},
        std::string{"client@01"},
        std::string{"*client01"},
        std::string{"client01\n"},
        std::string{"client\x01"},
        std::string{"cli\xc3\xa9nt"});

    REQUIRE_THROWS_AS(
        make_configured_client_identity_provider(make_client_id_config(id)),
        config_error);
}

TEST_CASE("client identity: an id that is not a string throws", tag)
{
    SECTION("the id is a number")
    {
        REQUIRE_THROWS_AS(
            make_configured_client_identity_provider(
                make_client_id_config(std::size_t{42})),
            config_error);
    }
    SECTION("the id is a bool")
    {
        REQUIRE_THROWS_AS(
            make_configured_client_identity_provider(
                make_client_id_config(true)),
            config_error);
    }
}
