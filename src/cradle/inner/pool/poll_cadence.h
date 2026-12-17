#ifndef CRADLE_INNER_POOL_POLL_CADENCE_H
#define CRADLE_INNER_POOL_POLL_CADENCE_H

#include <chrono>

namespace cradle {

class service_config;

// The bounded-backoff poll cadence of observe_until_terminal. initial is the
// first wait between two polls. cap is the maximum wait after the backoff.
// When the config keys are absent, the defaults keep the M2 inner behavior.
struct poll_cadence
{
    std::chrono::milliseconds initial{1};
    std::chrono::milliseconds cap{100};
};

// Reads pool/poll_interval_ms and pool/poll_max_interval_ms from the service
// config. When a key is absent, the reader uses the poll_cadence default for
// that key. Throws config_error when a value is not a number, is zero, is
// larger than the maximum value of a 32-bit signed integer, or when cap is
// less than initial.
poll_cadence
read_poll_cadence(service_config const& config);

} // namespace cradle

#endif
