#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_TEST_CLOCK_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_TEST_CLOCK_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace cradle {

// A manual clock for the AWS pool tests. The time starts at zero and changes
// only when a test calls advance(). Thus, a test can simulate a long run, for
// example 12 hours, with no real wait.
//
// The production code has no clock injection point yet. Thus, only the test
// fakes read this clock. The injection point into the mirror and the sync
// component is TENTATIVE.
//
// All members are safe to call from more than one thread.
class test_clock
{
 public:
    using duration = std::chrono::milliseconds;

    // Returns the simulated time since the start of the clock.
    duration
    now() const
    {
        std::scoped_lock lock{mutex_};
        return now_;
    }

    // Moves the simulated time forward by step, and wakes all waiters.
    void
    advance(duration step)
    {
        {
            std::scoped_lock lock{mutex_};
            now_ += step;
        }
        changed_.notify_all();
    }

    // Wakes all waiters, thus each waiter examines its stop flag again.
    void
    wake_all()
    {
        // The lock makes sure that no waiter misses the wake-up between the
        // test of its predicate and the start of its wait.
        {
            std::scoped_lock lock{mutex_};
        }
        changed_.notify_all();
    }

    // Blocks until the simulated time is deadline or later, or until stop
    // is true. Returns true when the deadline occurred. Returns false when
    // stop became true first. A caller that sets stop must then call
    // wake_all().
    bool
    wait_until(duration deadline, std::atomic<bool> const& stop)
    {
        std::unique_lock lock{mutex_};
        changed_.wait(lock, [&] { return now_ >= deadline || stop.load(); });
        return now_ >= deadline;
    }

 private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    duration now_{0};
};

} // namespace cradle

#endif
