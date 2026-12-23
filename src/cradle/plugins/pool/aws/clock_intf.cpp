#include <cradle/plugins/pool/aws/clock_intf.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace cradle {

namespace {

// The clock that gives the time of std::chrono::steady_clock.
class steady_clock_impl : public clock_intf
{
 public:
    time_point
    now() const override
    {
        return std::chrono::steady_clock::now();
    }

    bool
    wait_until(time_point deadline, std::atomic<bool> const& stop) override
    {
        std::unique_lock lock{mutex_};
        changed_.wait_until(lock, deadline, [&] { return stop.load(); });
        return now() >= deadline;
    }

    void
    wake_all() override
    {
        // The lock makes sure that no caller misses the wake-up between
        // the test of its predicate and the start of its wait.
        {
            std::scoped_lock lock{mutex_};
        }
        changed_.notify_all();
    }

 private:
    std::mutex mutex_;
    std::condition_variable changed_;
};

} // namespace

std::unique_ptr<clock_intf>
make_steady_clock()
{
    return std::make_unique<steady_clock_impl>();
}

} // namespace cradle
