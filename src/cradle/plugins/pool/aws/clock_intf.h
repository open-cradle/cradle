#ifndef CRADLE_PLUGINS_POOL_AWS_CLOCK_INTF_H
#define CRADLE_PLUGINS_POOL_AWS_CLOCK_INTF_H

#include <atomic>
#include <chrono>
#include <memory>

namespace cradle {

// The source of time for the components of the AWS pool, for example the
// local status mirror and the status sync component. A test can supply a
// manual clock. Thus, a test can examine a long time span, for example the
// staleness window, with no real wait.
//
// The time is monotonic. It does not have a relation to the wall-clock
// time.
//
// A realization must make all members safe to call from more than one
// thread.
class clock_intf
{
 public:
    using time_point = std::chrono::steady_clock::time_point;
    using duration = std::chrono::steady_clock::duration;

    virtual ~clock_intf() = default;

    // Returns the current time.
    virtual time_point
    now() const
        = 0;

    // Blocks until now() is deadline or later, or until stop is true.
    // Returns true when the deadline occurred. Returns false when stop
    // became true first. A caller that sets stop must then call
    // wake_all().
    virtual bool
    wait_until(time_point deadline, std::atomic<bool> const& stop)
        = 0;

    // Wakes all callers of wait_until, thus each caller examines its stop
    // flag again.
    virtual void
    wake_all()
        = 0;
};

// Makes a clock that gives the time of std::chrono::steady_clock. This is
// the clock of a production AWS pool.
std::unique_ptr<clock_intf>
make_steady_clock();

} // namespace cradle

#endif
