#include <cradle/inner/pool/poll_cadence.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

#include <catch2/catch.hpp>

#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/service/config.h>

using namespace cradle;
using namespace std::chrono_literals;
using Catch::Matchers::Contains;

static char const tag[] = "[unit][inner][pool][poll_cadence]";

namespace {

// The largest value that the reader accepts for a cadence bound.
constexpr std::size_t int32_max{
    static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())};

// Makes a config that holds only the given initial interval.
service_config
make_initial_only_config(config_value const& initial)
{
    return service_config{
        service_config_map{{pool_config_keys::POLL_INTERVAL_MS, initial}}};
}

// Makes a config that holds only the given cap.
service_config
make_cap_only_config(config_value const& cap)
{
    return service_config{
        service_config_map{{pool_config_keys::POLL_MAX_INTERVAL_MS, cap}}};
}

// Makes a config that holds the two cadence bounds.
service_config
make_cadence_config(config_value const& initial, config_value const& cap)
{
    return service_config{service_config_map{
        {pool_config_keys::POLL_INTERVAL_MS, initial},
        {pool_config_keys::POLL_MAX_INTERVAL_MS, cap}}};
}

// A part of the message that the range rule puts in its config_error.
std::string const range_text{"must be between 1 and 2147483647"};

} // namespace

TEST_CASE("poll_cadence: absent keys give the M2 defaults", tag)
{
    SECTION("empty config")
    {
        auto const cadence{read_poll_cadence(service_config{})};
        REQUIRE(cadence.initial == 1ms);
        REQUIRE(cadence.cap == 100ms);
    }

    SECTION("config with only unrelated keys")
    {
        service_config const config{service_config_map{
            {pool_config_keys::INPUT_SIZE_BOUNDARY, std::size_t{4096}},
            {generic_config_keys::TESTING, true}}};
        auto const cadence{read_poll_cadence(config)};
        REQUIRE(cadence.initial == 1ms);
        REQUIRE(cadence.cap == 100ms);
    }
}

TEST_CASE("poll_cadence: configured keys give the configured values", tag)
{
    SECTION("both keys set")
    {
        auto const cadence{read_poll_cadence(
            make_cadence_config(std::size_t{7}, std::size_t{250}))};
        REQUIRE(cadence.initial == 7ms);
        REQUIRE(cadence.cap == 250ms);
    }

    SECTION("only the initial interval set; the cap keeps its default")
    {
        auto const cadence{
            read_poll_cadence(make_initial_only_config(std::size_t{20}))};
        REQUIRE(cadence.initial == 20ms);
        REQUIRE(cadence.cap == 100ms);
    }

    SECTION("only the cap set; the initial interval keeps its default")
    {
        auto const cadence{
            read_poll_cadence(make_cap_only_config(std::size_t{5000}))};
        REQUIRE(cadence.initial == 1ms);
        REQUIRE(cadence.cap == 5000ms);
    }
}

TEST_CASE("poll_cadence: a value of the wrong type throws config_error", tag)
{
    SECTION("initial interval is a string")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_initial_only_config(std::string{"10"})),
            config_error);
    }

    SECTION("initial interval is a bool")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_initial_only_config(true)), config_error);
    }

    SECTION("cap is a string")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_cap_only_config(std::string{"100"})),
            config_error);
    }

    SECTION("cap is a bool")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_cap_only_config(false)), config_error);
    }
}

TEST_CASE("poll_cadence: cap less than initial throws config_error", tag)
{
    SECTION("both keys set, cap one less than initial")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(
                make_cadence_config(std::size_t{50}, std::size_t{49})),
            config_error);
    }

    SECTION("cap of 1 below an initial interval of 2")
    {
        auto const config{make_cadence_config(std::size_t{2}, std::size_t{1})};
        REQUIRE_THROWS_AS(read_poll_cadence(config), config_error);
        REQUIRE_THROWS_WITH(
            read_poll_cadence(config), Contains("must not be less than"));
    }

    SECTION("only the initial interval set, above the default cap")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_initial_only_config(std::size_t{101})),
            config_error);
    }

    SECTION("initial interval at the default cap is accepted")
    {
        auto const cadence{
            read_poll_cadence(make_initial_only_config(std::size_t{100}))};
        REQUIRE(cadence.initial == 100ms);
        REQUIRE(cadence.cap == 100ms);
    }
}

TEST_CASE("poll_cadence: range limits of each bound", tag)
{
    SECTION("initial interval of 0 throws config_error")
    {
        REQUIRE_THROWS_AS(
            read_poll_cadence(make_initial_only_config(std::size_t{0})),
            config_error);
    }

    SECTION("cap of 0 throws config_error")
    {
        // The message check makes sure that the range rule throws, and not
        // the rule that cap must not be less than initial.
        auto const config{make_cap_only_config(std::size_t{0})};
        REQUIRE_THROWS_AS(read_poll_cadence(config), config_error);
        REQUIRE_THROWS_WITH(read_poll_cadence(config), Contains(range_text));
    }

    SECTION("initial interval above INT32_MAX throws config_error")
    {
        auto const config{make_cadence_config(int32_max + 1, int32_max + 1)};
        REQUIRE_THROWS_AS(read_poll_cadence(config), config_error);
        REQUIRE_THROWS_WITH(
            read_poll_cadence(config),
            Contains(pool_config_keys::POLL_INTERVAL_MS)
                && Contains(range_text));
    }

    SECTION("cap above INT32_MAX throws config_error")
    {
        auto const config{make_cap_only_config(int32_max + 1)};
        REQUIRE_THROWS_AS(read_poll_cadence(config), config_error);
        REQUIRE_THROWS_WITH(read_poll_cadence(config), Contains(range_text));
    }

    SECTION("bounds of 1 and INT32_MAX are accepted")
    {
        auto const cadence{
            read_poll_cadence(make_cadence_config(std::size_t{1}, int32_max))};
        REQUIRE(cadence.initial == 1ms);
        REQUIRE(
            cadence.cap
            == std::chrono::milliseconds{
                std::numeric_limits<std::int32_t>::max()});
    }

    SECTION("initial interval equal to cap is accepted")
    {
        auto const cadence{read_poll_cadence(
            make_cadence_config(std::size_t{30}, std::size_t{30}))};
        REQUIRE(cadence.initial == 30ms);
        REQUIRE(cadence.cap == 30ms);
    }

    SECTION("both bounds at INT32_MAX are accepted")
    {
        auto const cadence{
            read_poll_cadence(make_cadence_config(int32_max, int32_max))};
        REQUIRE(cadence.initial == cadence.cap);
        REQUIRE(
            cadence.initial
            == std::chrono::milliseconds{
                std::numeric_limits<std::int32_t>::max()});
    }
}
