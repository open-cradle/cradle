#include <cradle/inner/pool/poll_cadence.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

#include <fmt/format.h>

#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/service/config.h>

namespace cradle {

namespace {

// The largest value that the reader accepts for a cadence bound, in
// milliseconds. This limit prevents an overflow in the backoff step.
constexpr std::size_t max_poll_bound_ms{
    static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())};

// Reads one cadence bound. Returns default_value when the key is absent.
// Throws config_error when the value is not a number (from service_config),
// is zero, or is too large.
std::chrono::milliseconds
read_poll_bound(
    service_config const& config,
    std::string const& key,
    std::chrono::milliseconds default_value)
{
    auto const opt_value{config.get_optional_number(key)};
    if (!opt_value)
    {
        return default_value;
    }
    if (*opt_value == 0 || *opt_value > max_poll_bound_ms)
    {
        throw config_error{fmt::format(
            "config \"{}\" must be between 1 and {}, but it is {}",
            key,
            max_poll_bound_ms,
            *opt_value)};
    }
    return std::chrono::milliseconds{
        static_cast<std::chrono::milliseconds::rep>(*opt_value)};
}

} // namespace

poll_cadence
read_poll_cadence(service_config const& config)
{
    poll_cadence const defaults;
    poll_cadence cadence;
    cadence.initial = read_poll_bound(
        config, pool_config_keys::POLL_INTERVAL_MS, defaults.initial);
    cadence.cap = read_poll_bound(
        config, pool_config_keys::POLL_MAX_INTERVAL_MS, defaults.cap);
    if (cadence.cap < cadence.initial)
    {
        throw config_error{fmt::format(
            "config \"{}\" ({}) must not be less than config \"{}\" ({})",
            pool_config_keys::POLL_MAX_INTERVAL_MS,
            cadence.cap.count(),
            pool_config_keys::POLL_INTERVAL_MS,
            cadence.initial.count())};
    }
    return cadence;
}

} // namespace cradle
