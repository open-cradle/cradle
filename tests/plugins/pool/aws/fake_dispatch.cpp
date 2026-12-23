#include "fake_dispatch.h"

#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>
#include <cradle/plugins/pool/local/local_worker.h>

#include "fake_job_store.h"

namespace cradle {

namespace {

// Makes the next record of a job from the held record: the same attempt, the
// next version, the given status, and no wait reason.
versioned_job_record
make_next_record(versioned_job_record const& held, job_status status)
{
    versioned_job_record next{held};
    next.record.status = status;
    next.version = held.version + 1;
    next.wait_reason.reset();
    next.failure_kind.reset();
    return next;
}

} // namespace

fake_dispatch::fake_dispatch(
    inner_resources& resources,
    cas_intf& cas,
    ac_intf& ac,
    fake_job_store& jobs,
    test_clock& clock,
    std::chrono::milliseconds start_delay,
    std::string name)
    : resources_{resources},
      cas_{cas},
      ac_{ac},
      jobs_{jobs},
      clock_{clock},
      name_{std::move(name)},
      start_delay_{start_delay}
{
}

fake_dispatch::~fake_dispatch()
{
    stop();
}

std::string const&
fake_dispatch::name() const
{
    return name_;
}

cppcoro::task<void>
fake_dispatch::dispatch(job_id id, job_spec spec)
{
    ++dispatch_calls_;
    std::scoped_lock lock{mutex_};
    if (dispatch_error_)
    {
        std::rethrow_exception(dispatch_error_);
    }
    if (stopped_)
    {
        throw std::logic_error{name_ + ": dispatch after stop"};
    }
    accepted_specs_.push_back(spec);
    auto const start_at{clock_.now() + start_delay_};
    ++running_threads_;
    threads_.emplace_back([this,
                           id = std::move(id),
                           spec = std::move(spec),
                           start_at,
                           run_duration = run_duration_]() mutable {
        run_job(std::move(id), std::move(spec), start_at, run_duration);
    });
    co_return;
}

void
fake_dispatch::run_job(
    job_id id,
    job_spec spec,
    test_clock::duration start_at,
    test_clock::duration run_duration)
{
    auto const finish{[this] {
        {
            std::scoped_lock lock{mutex_};
            --running_threads_;
        }
        idle_changed_.notify_all();
    }};
    // After a duplicate delivery, the result is in the action cache. Then
    // the next attempt reads it, and the provider does not run again.
    bool reuse_result{false};
    try
    {
        // Each pass of this loop is one attempt.
        while (true)
        {
            // Step 1: the job waits in the queue until a worker is free.
            if (!clock_.wait_until(start_at, stop_requested_))
            {
                finish();
                return;
            }

            // Step 2: the worker takes the job.
            auto const queued{jobs_.peek_record(id)};
            if (!queued)
            {
                finish();
                return;
            }
            auto const running{make_next_record(*queued, job_status::running)};
            if (!cppcoro::sync_wait(jobs_.write_status(running)))
            {
                finish();
                return;
            }
            // Step 3: the simulated provider time. The end time comes
            // before the count changes, thus a test that waits for the
            // count cannot move the clock before this read.
            auto const run_until{clock_.now() + run_duration};
            ++started_jobs_;
            if (!clock_.wait_until(run_until, stop_requested_))
            {
                finish();
                return;
            }

            // An armed worker loss stops this attempt before the provider
            // runs.
            bool interrupted{false};
            {
                std::scoped_lock lock{mutex_};
                interrupted = take_armed(armed_losses_, spec.key);
            }

            // Step 4: the M2 worker runs the provider. It writes the
            // result to the CAS and the action cache. It writes its own
            // status records to a private store, from which this fake
            // reads the outcome. After a duplicate delivery, the result
            // comes from the action cache.
            std::optional<job_record> outcome;
            std::string worker_error;
            if (!interrupted && reuse_result)
            {
                auto const digest{cppcoro::sync_wait(ac_.get(spec.key))};
                if (digest)
                {
                    job_record found{running.record};
                    found.status = job_status::succeeded;
                    found.output_digest = *digest;
                    outcome = found;
                }
                else
                {
                    worker_error = "no action cache entry";
                }
            }
            else if (!interrupted)
            {
                ++provider_runs_;
                auto worker_store{
                    make_memory_mutable_store(name_ + "/worker")};
                auto worker{make_local_worker(
                    resources_, cas_, ac_, *worker_store, name_ + "/worker")};
                try
                {
                    cppcoro::sync_wait(worker->execute(spec, id));
                    auto const bytes{cppcoro::sync_wait(
                        worker_store->get(job_record_key(id)))};
                    if (bytes)
                    {
                        outcome = deserialize_job_record(*bytes);
                    }
                }
                catch (std::exception const& e)
                {
                    worker_error = e.what();
                }
                // An armed duplicate delivery applies only after a
                // provider run with success.
                if (outcome && outcome->status == job_status::succeeded)
                {
                    std::scoped_lock lock{mutex_};
                    if (take_armed(armed_duplicates_, spec.key))
                    {
                        interrupted = true;
                        reuse_result = true;
                    }
                }
            }

            // A loss or a duplicate delivery: the AWS side writes a
            // requeue, or failed at the attempt bound. The next start time
            // comes before the write. Thus, a test that sees the requeue
            // and then moves the clock cannot move it before this read.
            if (interrupted)
            {
                test_clock::duration next_start{};
                test_clock::duration next_duration{};
                {
                    std::scoped_lock lock{mutex_};
                    next_start = clock_.now() + start_delay_;
                    next_duration = run_duration_;
                }
                auto const written{
                    cppcoro::sync_wait(jobs_.write_interruption(id))};
                if (!written || written->record.status != job_status::queued)
                {
                    if (written)
                    {
                        ++finished_jobs_;
                    }
                    finish();
                    return;
                }
                start_at = next_start;
                run_duration = next_duration;
                continue;
            }

            // Step 5: the terminal status.
            auto terminal{make_next_record(running, job_status::failed)};
            if (outcome && outcome->status == job_status::succeeded)
            {
                terminal.record.status = job_status::succeeded;
                terminal.record.output_digest = outcome->output_digest;
            }
            else
            {
                terminal.failure_kind = job_failure_kind::provider_error;
                terminal.record.error
                    = outcome ? outcome->error
                              : "the worker gave no terminal record: "
                                    + worker_error;
            }
            if (cppcoro::sync_wait(jobs_.write_status(terminal)))
            {
                ++finished_jobs_;
            }
            break;
        }
    }
    catch (...)
    {
        // A test fake must not end the process. The job stays non-terminal,
        // and the test sees that.
    }
    finish();
}

bool
fake_dispatch::take_armed(
    std::map<request_key, std::size_t>& faults, request_key const& key)
{
    auto const it{faults.find(key)};
    if (it == faults.end())
    {
        return false;
    }
    if (--it->second == 0)
    {
        faults.erase(it);
    }
    return true;
}

void
fake_dispatch::inject_worker_loss(request_key const& key, std::size_t count)
{
    if (count == 0)
    {
        return;
    }
    std::scoped_lock lock{mutex_};
    armed_losses_[key] += count;
}

void
fake_dispatch::inject_duplicate_delivery(request_key const& key)
{
    std::scoped_lock lock{mutex_};
    ++armed_duplicates_[key];
}

std::size_t
fake_dispatch::provider_runs() const
{
    return provider_runs_;
}

void
fake_dispatch::set_run_duration(std::chrono::hours duration)
{
    std::scoped_lock lock{mutex_};
    run_duration_ = duration;
}

void
fake_dispatch::set_start_delay(std::chrono::milliseconds delay)
{
    std::scoped_lock lock{mutex_};
    start_delay_ = delay;
}

void
fake_dispatch::set_dispatch_error(std::exception_ptr error)
{
    std::scoped_lock lock{mutex_};
    dispatch_error_ = std::move(error);
}

void
fake_dispatch::stop()
{
    std::vector<std::thread> threads;
    {
        std::scoped_lock lock{mutex_};
        if (stopped_)
        {
            return;
        }
        stopped_ = true;
        threads.swap(threads_);
    }
    stop_requested_ = true;
    clock_.wake_all();
    for (auto& thread : threads)
    {
        thread.join();
    }
}

void
fake_dispatch::wait_until_idle()
{
    std::unique_lock lock{mutex_};
    idle_changed_.wait(lock, [this] { return running_threads_ == 0; });
}

std::size_t
fake_dispatch::dispatch_calls() const
{
    return dispatch_calls_;
}

std::size_t
fake_dispatch::started_jobs() const
{
    return started_jobs_;
}

std::size_t
fake_dispatch::finished_jobs() const
{
    return finished_jobs_;
}

std::vector<job_spec>
fake_dispatch::accepted_specs() const
{
    std::scoped_lock lock{mutex_};
    return accepted_specs_;
}

} // namespace cradle
