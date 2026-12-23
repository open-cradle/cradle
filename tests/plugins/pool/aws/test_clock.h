#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_TEST_CLOCK_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_TEST_CLOCK_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <set>

#include <cradle/plugins/pool/aws/clock_intf.h>

namespace cradle {

// A manual clock for the AWS pool tests. The time starts at zero and changes
// only when a test calls advance(). Thus, a test can simulate a long run, for
// example 12 hours, with no real wait.
//
// The test fakes read this clock directly. The production code reads it
// through test_clock_ref, which is a clock_intf.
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
        ++waiters_;
        auto const slot{deadlines_.insert(deadline)};
        // Tell wait_for_waiters that a waiter came.
        changed_.notify_all();
        changed_.wait(lock, [&] { return now_ >= deadline || stop.load(); });
        deadlines_.erase(slot);
        --waiters_;
        return now_ >= deadline;
    }

    // Blocks until a caller waits in wait_until with a deadline later than
    // after. Returns the earliest such deadline. Returns std::nullopt when
    // the real-time limit ends first. A test uses this member to move the
    // clock exactly to the next deadline of a different thread, after
    // that thread handled its previous deadline.
    std::optional<duration>
    wait_for_deadline_after(
        duration after,
        std::chrono::milliseconds limit = std::chrono::milliseconds{10000})
    {
        std::unique_lock lock{mutex_};
        bool const found{changed_.wait_for(lock, limit, [&] {
            return deadlines_.upper_bound(after) != deadlines_.end();
        })};
        if (!found)
        {
            return std::nullopt;
        }
        return *deadlines_.upper_bound(after);
    }

    // Blocks until n or more callers wait in wait_until, thus the deadline
    // of each is fixed. Returns false when the real-time limit ends first.
    // A test uses this member to move the clock only after a different
    // thread started its wait.
    bool
    wait_for_waiters(
        std::size_t n,
        std::chrono::milliseconds limit = std::chrono::milliseconds{10000})
    {
        std::unique_lock lock{mutex_};
        return changed_.wait_for(lock, limit, [&] { return waiters_ >= n; });
    }

 private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    duration now_{0};
    std::size_t waiters_{0};
    // The deadline of each caller that waits in wait_until.
    std::multiset<duration> deadlines_;
};

// A clock_intf that gives the time of a test_clock. The time of the
// test_clock is the time since clock_intf::time_point{}. Thus, a test can
// give the manual clock to the production code, for example to the local
// status mirror or to aws_pool_factories::make_clock.
//
// This object does not own the test_clock. The test_clock must stay valid
// for the life of this object.
class test_clock_ref : public clock_intf
{
 public:
    explicit test_clock_ref(test_clock& clock) : clock_{clock}
    {
    }

    time_point
    now() const override
    {
        return time_point{} + clock_.now();
    }

    bool
    wait_until(time_point deadline, std::atomic<bool> const& stop) override
    {
        // Round up, thus the wait does not end before the deadline.
        return clock_.wait_until(
            std::chrono::ceil<test_clock::duration>(deadline - time_point{}),
            stop);
    }

    void
    wake_all() override
    {
        clock_.wake_all();
    }

 private:
    test_clock& clock_;
};

// Makes a clock_intf that gives the time of clock. The caller must keep
// clock valid for the life of the result.
inline std::unique_ptr<clock_intf>
make_test_clock_ref(test_clock& clock)
{
    return std::make_unique<test_clock_ref>(clock);
}

} // namespace cradle

#endif
