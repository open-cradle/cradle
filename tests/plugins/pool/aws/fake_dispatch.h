#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_DISPATCH_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_DISPATCH_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <exception>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>

#include "test_clock.h"

namespace cradle {

class ac_intf;
class cas_intf;
class fake_job_store;
class inner_resources;

// A fake of the dispatch port, for tests only. It plays the AWS queue and
// the AWS worker in process. For each dispatched job, it starts a thread
// that does these steps:
// 1. Waits until the start delay is over on the test clock.
// 2. Writes running through the fake job store, at the next version.
// 3. Waits until the run duration is over on the test clock.
// 4. Runs the job with the M2 worker (local_worker). The worker writes the
//    result to the given CAS and the given action cache.
// 5. Writes the terminal status through the fake job store, at the next
//    version.
// When the start delay and the run duration are zero, the job runs with no
// clock wait. A test can arm a worker loss or a duplicate delivery for a
// request key. Then the job writes a requeue and does the steps again at
// the next attempt.
//
// The fake does not own its dependencies. The caller must keep them valid
// until stop() returns or the fake is destroyed.
class fake_dispatch : public job_dispatch_intf
{
 public:
    fake_dispatch(
        inner_resources& resources,
        cas_intf& cas,
        ac_intf& ac,
        fake_job_store& jobs,
        test_clock& clock,
        std::chrono::milliseconds start_delay,
        std::string name = "fake_dispatch");

    // Calls stop().
    ~fake_dispatch() override;

    fake_dispatch(fake_dispatch const&) = delete;
    fake_dispatch&
    operator=(fake_dispatch const&)
        = delete;

    std::string const&
    name() const override;

    // Records the job, and starts its thread. Returns at once, as a queue
    // does when it accepts a job. When a dispatch error is set, throws that
    // error and starts no thread.
    cppcoro::task<void>
    dispatch(job_id id, job_spec spec) override;

    // Sets the simulated run length on the test clock, for jobs that the
    // fake dispatches after this call.
    void
    set_run_duration(std::chrono::hours duration);

    // Sets the start delay on the test clock, for jobs that the fake
    // dispatches after this call.
    void
    set_start_delay(std::chrono::milliseconds delay);

    // When error is not null, each later dispatch call throws error. A null
    // value stops the throws.
    void
    set_dispatch_error(std::exception_ptr error);

    // Stops the clock waits of all job threads, and joins the threads. A
    // job that waits on the clock ends with no status write. Does nothing
    // when the fake is stopped already.
    void
    stop();

    // Blocks until each dispatched job has ended.
    void
    wait_until_idle();

    // Returns the number of dispatch calls, also the calls that threw.
    std::size_t
    dispatch_calls() const;

    // Returns the number of jobs that wrote running.
    std::size_t
    started_jobs() const;

    // Returns the number of jobs that wrote a terminal status.
    std::size_t
    finished_jobs() const;

    // Returns a copy of each job spec that the fake accepted, in order.
    std::vector<job_spec>
    accepted_specs() const;

    // Arms count losses of the worker for the job of key. When a job of key
    // wrote running and its run duration is over, one armed loss stops the
    // worker before the provider runs. Then the fake job store writes the
    // interruption (see fake_job_store::write_interruption): a requeue, or
    // failed at the attempt bound. After a requeue, the job waits for the
    // start delay again, and then the run continues at the next attempt.
    void
    inject_worker_loss(request_key const& key, std::size_t count = 1);

    // Arms one duplicate delivery of the dispatch message of the job of
    // key. When the provider of a job of key ran with success, the fake
    // does not write the terminal status. The second copy of the message
    // makes the fake job store write the interruption, as a lost worker
    // does. After a requeue, the job waits for the start delay again, and
    // writes running. Then it reads the result from the action cache with
    // no second provider run, and writes succeeded.
    void
    inject_duplicate_delivery(request_key const& key);

    // Returns the number of provider runs of the M2 worker.
    std::size_t
    provider_runs() const;

 private:
    // Takes one armed fault of key from faults, and returns true. Returns
    // false when faults has no armed fault of key.
    bool
    take_armed(
        std::map<request_key, std::size_t>& faults, request_key const& key);

    // The body of one job thread.
    void
    run_job(
        job_id id,
        job_spec spec,
        test_clock::duration start_at,
        test_clock::duration run_duration);

    inner_resources& resources_;
    cas_intf& cas_;
    ac_intf& ac_;
    fake_job_store& jobs_;
    test_clock& clock_;
    std::string const name_;

    // Locks all members below it, except the atomics.
    mutable std::mutex mutex_;
    std::condition_variable idle_changed_;
    test_clock::duration start_delay_;
    test_clock::duration run_duration_{0};
    std::exception_ptr dispatch_error_;
    std::vector<job_spec> accepted_specs_;
    std::vector<std::thread> threads_;
    std::map<request_key, std::size_t> armed_losses_;
    std::map<request_key, std::size_t> armed_duplicates_;
    std::size_t running_threads_{0};
    bool stopped_{false};

    std::atomic<bool> stop_requested_{false};
    std::atomic<std::size_t> dispatch_calls_{0};
    std::atomic<std::size_t> started_jobs_{0};
    std::atomic<std::size_t> finished_jobs_{0};
    std::atomic<std::size_t> provider_runs_{0};
};

} // namespace cradle

#endif
