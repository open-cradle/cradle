#include <cradle/plugins/pool/aws/status_sync.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/utilities/logging.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>

namespace cradle {

namespace {

// The limits of the settings.
constexpr std::chrono::seconds min_receive_wait{1};
constexpr std::chrono::seconds max_receive_wait{20};
constexpr std::chrono::seconds min_retry_backoff{1};

// The first backoff time after a fault.
constexpr std::chrono::seconds initial_backoff{1};

// The signal that a stop request ends the current step. It does not derive
// from std::exception, thus a handler of faults does not catch it.
struct stop_signal
{
};

// The fault of a catch-up that takes more than resync_bound.
class catch_up_timeout : public std::runtime_error
{
 public:
    using std::runtime_error::runtime_error;
};

std::shared_ptr<spdlog::logger>
sync_logger()
{
    return ensure_logger("aws_status_sync");
}

// Throws std::invalid_argument when settings has a value that is not
// valid.
status_sync_settings
validate_settings(status_sync_settings settings)
{
    if (settings.receive_wait < min_receive_wait
        || settings.receive_wait > max_receive_wait)
    {
        throw std::invalid_argument{fmt::format(
            "status_sync: receive_wait is {} s; the value must be in the "
            "range {} to {} s",
            settings.receive_wait.count(),
            min_receive_wait.count(),
            max_receive_wait.count())};
    }
    if (settings.catch_up_receive_wait.count() < 0
        || settings.catch_up_receive_wait > max_receive_wait)
    {
        throw std::invalid_argument{fmt::format(
            "status_sync: catch_up_receive_wait is {} s; the value must be "
            "in the range 0 to {} s",
            settings.catch_up_receive_wait.count(),
            max_receive_wait.count())};
    }
    if (settings.retry_backoff_cap < min_retry_backoff)
    {
        throw std::invalid_argument{fmt::format(
            "status_sync: retry_backoff_cap is {} s; the value must be {} s "
            "or more",
            settings.retry_backoff_cap.count(),
            min_retry_backoff.count())};
    }
    return settings;
}

} // namespace

status_sync::status_sync(
    local_status_mirror& mirror,
    status_channel_intf& channel,
    authoritative_job_store_intf& jobs,
    ac_intf& ac,
    tracked_job_store& persistence,
    clock_intf& clock,
    status_sync_settings settings)
    : mirror_{mirror},
      channel_{channel},
      jobs_{jobs},
      ac_{&ac},
      persistence_{persistence},
      clock_{clock},
      settings_{validate_settings(std::move(settings))}
{
}

status_sync::status_sync(
    local_status_mirror& mirror,
    status_channel_intf& channel,
    authoritative_job_store_intf& jobs,
    clock_intf& clock,
    status_sync_settings settings)
    : mirror_{mirror},
      channel_{channel},
      jobs_{jobs},
      ac_{nullptr},
      persistence_{mirror.persistence()},
      clock_{clock},
      settings_{validate_settings(std::move(settings))}
{
}

status_sync::~status_sync()
{
    stop_thread();
}

void
status_sync::start()
{
    std::scoped_lock lock{control_mutex_};
    if (state_.load() != sync_state::stopped || thread_.joinable())
    {
        return;
    }
    start_thread();
}

void
status_sync::start_thread()
{
    stop_.store(false);
    state_.store(loaded_ ? sync_state::catching_up : sync_state::loading);
    thread_ = std::thread{[this] { run(); }};
}

cppcoro::task<void>
status_sync::shutdown()
{
    stop_thread();
    co_return;
}

cppcoro::task<void>
status_sync::restart()
{
    stop_thread();
    std::scoped_lock lock{control_mutex_};
    if (thread_.joinable())
    {
        co_return;
    }
    mirror_.mark_all_unconfirmed(staleness_reason::resynchronizing);
    if (!unconfirmed_since_)
    {
        unconfirmed_since_ = clock_.now();
    }
    start_thread();
}

void
status_sync::stop_thread()
{
    std::scoped_lock lock{control_mutex_};
    if (!thread_.joinable())
    {
        state_.store(sync_state::stopped);
        return;
    }
    stop_.store(true);
    // The interrupt ends a receive that waits. The wake-up ends a backoff
    // wait on the clock.
    channel_.interrupt();
    clock_.wake_all();
    thread_.join();
    state_.store(sync_state::stopped);
}

sync_state
status_sync::state() const
{
    return state_.load();
}

status_sync_settings const&
status_sync::settings() const
{
    return settings_;
}

bool
status_sync::sweep_enabled() const
{
    return settings_.reconcile_interval.count() > 0
           && settings_.reconcile_batch_max > 0;
}

void
status_sync::throw_if_stopped() const
{
    if (stop_.load())
    {
        throw stop_signal{};
    }
}

void
status_sync::load_state()
{
    auto loaded{cppcoro::sync_wait(mirror_.load())};
    pending_unreadable_ = std::move(loaded.unreadable);
    known_generation_ = std::move(loaded.channel_generation);
    loaded_last_confirmed_ = loaded.last_confirmed;
    last_confirmed_at_.reset();
    loaded_ = true;
    // The load makes each non-terminal entry unconfirmed.
    if (!unconfirmed_since_)
    {
        unconfirmed_since_ = clock_.now();
    }
    if (!pending_unreadable_.empty())
    {
        sync_logger()->warn(
            "status channel {}: {} tracked jobs have no intact persisted "
            "entry; the catch-up reads them",
            channel_.channel_name(),
            pending_unreadable_.size());
    }
}

bool
status_sync::can_use_buffered_path(std::string const& generation) const
{
    if (!pending_unreadable_.empty() || !known_generation_
        || *known_generation_ != generation)
    {
        return false;
    }
    clock_intf::duration offline{};
    if (last_confirmed_at_)
    {
        offline = clock_.now() - *last_confirmed_at_;
    }
    else if (loaded_last_confirmed_)
    {
        // The persisted time is a wall-clock time, because it must stay
        // valid across a restart of the process.
        auto const since{
            std::chrono::system_clock::now() - *loaded_last_confirmed_};
        offline = std::max(
            clock_intf::duration::zero(),
            std::chrono::duration_cast<clock_intf::duration>(since));
    }
    else
    {
        return false;
    }
    return offline < settings_.offline_window;
}

void
status_sync::drain(
    std::vector<status_change_message> held,
    bool must_receive,
    clock_intf::time_point deadline)
{
    if (held.empty() && !must_receive)
    {
        return;
    }
    apply_and_acknowledge(std::move(held));
    for (;;)
    {
        if (clock_.now() > deadline)
        {
            throw catch_up_timeout{"the drain took more than resync_bound"};
        }
        auto messages{cppcoro::sync_wait(
            channel_.receive(settings_.catch_up_receive_wait))};
        throw_if_stopped();
        if (messages.empty())
        {
            return;
        }
        apply_and_acknowledge(std::move(messages));
    }
}

void
status_sync::record_confirmation(bool force)
{
    auto const now{clock_.now()};
    if (!known_generation_
        || (!force && last_recorded_at_
            && now - *last_recorded_at_ < confirmation_record_interval))
    {
        return;
    }
    // Set the time also when the put fails, thus a fault does not make
    // the rate higher.
    last_recorded_at_ = now;
    try
    {
        cppcoro::sync_wait(persistence_.record_confirmation(
            *known_generation_, std::chrono::system_clock::now()));
    }
    catch (std::exception const& e)
    {
        sync_logger()->warn(
            "status channel {}: could not persist the confirmation: {}",
            channel_.channel_name(),
            e.what());
    }
}

void
status_sync::apply_snapshot(clock_intf::time_point deadline)
{
    auto ids{mirror_.tracked_non_terminal()};
    // An unreadable job that a read-through added to the mirror is already
    // in ids, or is final for this client.
    std::map<job_id, request_key> unreadable;
    for (auto const& job : pending_unreadable_)
    {
        if (!mirror_.find_entry(job.id)
            && unreadable.emplace(job.id, job.key).second)
        {
            ids.push_back(job.id);
        }
    }
    for (std::size_t first{0}; first < ids.size(); first += snapshot_batch_max)
    {
        if (clock_.now() > deadline)
        {
            throw catch_up_timeout{"the snapshot took more than resync_bound"};
        }
        auto const last{std::min(ids.size(), first + snapshot_batch_max)};
        std::vector<job_id> batch(
            ids.begin() + static_cast<std::ptrdiff_t>(first),
            ids.begin() + static_cast<std::ptrdiff_t>(last));
        auto items{cppcoro::sync_wait(jobs_.get_records(std::move(batch)))};
        throw_if_stopped();
        for (auto& item : items)
        {
            if (item.record)
            {
                apply_snapshot_record(std::move(*item.record), unreadable);
            }
            else
            {
                resolve_absent_record(item.id, unreadable);
                throw_if_stopped();
            }
        }
    }
}

void
status_sync::apply_snapshot_record(
    versioned_job_record record,
    std::map<job_id, request_key> const& unreadable)
{
    if (unreadable.contains(record.record.id))
    {
        cppcoro::sync_wait(
            mirror_.track(std::move(record), confirmation_state::confirmed));
        return;
    }
    cppcoro::sync_wait(mirror_.apply(std::move(record)));
}

void
status_sync::resolve_absent_record(
    job_id const& id, std::map<job_id, request_key> const& unreadable)
{
    // The base record is the held record, or a record at version 0 for an
    // unreadable job. Version 0 is lower than each written version.
    versioned_job_record base;
    auto const entry{mirror_.find_entry(id)};
    if (entry)
    {
        if (is_terminal(entry->applied.record.status) || entry->detached
            || entry->lost)
        {
            return;
        }
        base = entry->applied;
    }
    else
    {
        auto const it{unreadable.find(id)};
        if (it == unreadable.end())
        {
            return;
        }
        base.record.id = id;
        base.record.key = it->second;
        base.record.pool_name = persistence_.pool_name();
        base.version = 0;
    }

    std::optional<digest> output;
    if (ac_ != nullptr)
    {
        output = cppcoro::sync_wait(ac_->get(base.record.key));
    }
    if (output)
    {
        // The run completed, and the record expired after that.
        versioned_job_record done{base};
        done.record.status = job_status::succeeded;
        done.record.output_digest = std::move(*output);
        done.record.error.clear();
        done.version = base.version + 1;
        done.wait_reason.reset();
        done.failure_kind.reset();
        if (entry)
        {
            cppcoro::sync_wait(mirror_.apply(std::move(done)));
        }
        else
        {
            cppcoro::sync_wait(
                mirror_.track(std::move(done), confirmation_state::confirmed));
        }
        return;
    }

    // The record and the result are both absent. The job is lost.
    if (!entry)
    {
        cppcoro::sync_wait(
            mirror_.track(std::move(base), confirmation_state::unconfirmed));
    }
    mirror_.mark_lost(id);
    sync_logger()->warn(
        "status channel {}: the record of job {} is absent, and the action "
        "cache has no result for it; the job is lost",
        channel_.channel_name(),
        id);
}

void
status_sync::run()
{
    try
    {
        clock_intf::duration backoff{initial_backoff};
        clock_intf::time_point next_sweep{};
        // True while the component is live. False before the first
        // catch-up and after each fault.
        bool is_live{false};
        bool after_fault{false};
        while (!stop_.load())
        {
            std::optional<staleness_reason> fault;
            try
            {
                if (!loaded_)
                {
                    state_.store(sync_state::loading);
                    load_state();
                    throw_if_stopped();
                }
                if (!is_live)
                {
                    catch_up(after_fault);
                    is_live = true;
                    after_fault = false;
                    backoff = initial_backoff;
                    next_sweep = clock_.now() + settings_.reconcile_interval;
                }
                else
                {
                    live_cycle(next_sweep);
                }
            }
            catch (stop_signal const&)
            {
                // Do not apply or acknowledge after a stop request. The
                // channel gives the messages again later.
                break;
            }
            catch (aws_credentials_expired_error const& e)
            {
                sync_logger()->warn(
                    "status channel {}: the credentials expired: {}",
                    channel_.channel_name(),
                    e.what());
                fault = staleness_reason::credentials_expired;
            }
            catch (std::exception const& e)
            {
                sync_logger()->warn(
                    "status channel {}: the status sync failed: {}",
                    channel_.channel_name(),
                    e.what());
                fault = staleness_reason::disconnected;
            }
            if (stop_.load())
            {
                break;
            }
            if (fault)
            {
                is_live = false;
                after_fault = true;
                handle_fault(*fault);
                wait_backoff(backoff);
                backoff = std::min<clock_intf::duration>(
                    backoff * 2, settings_.retry_backoff_cap);
            }
        }
    }
    catch (std::exception const& e)
    {
        // Do not let an exception end the process. The thread ends.
        sync_logger()->error(
            "status channel {}: the status sync stopped on an error: {}",
            channel_.channel_name(),
            e.what());
        stop_after_error();
    }
    catch (...)
    {
        sync_logger()->error(
            "status channel {}: the status sync stopped on an unknown error",
            channel_.channel_name());
        stop_after_error();
    }
}

void
status_sync::stop_after_error()
{
    // No receive occurs after this point. Thus, the entries must not stay
    // confirmed.
    try
    {
        enter_disconnected(staleness_reason::disconnected);
    }
    catch (...)
    {
        state_.store(sync_state::disconnected);
    }
}

void
status_sync::catch_up(bool after_fault)
{
    auto const deadline{clock_.now() + settings_.resync_bound};
    if (!after_fault)
    {
        state_.store(sync_state::catching_up);
    }

    // Step 1: receive first, and hold the messages.
    auto held{
        cppcoro::sync_wait(channel_.receive(settings_.catch_up_receive_wait))};
    throw_if_stopped();
    if (after_fault)
    {
        // The receive succeeded again.
        state_.store(sync_state::catching_up);
        mirror_.mark_all_unconfirmed(staleness_reason::resynchronizing);
    }

    // Step 2: choose the path. Steps 3 and 4: the snapshot, if necessary,
    // and the drain.
    auto generation{cppcoro::sync_wait(channel_.generation())};
    throw_if_stopped();
    bool const buffered{can_use_buffered_path(generation)};
    if (!buffered)
    {
        sync_logger()->info(
            "status channel {}: the catch-up reads a snapshot",
            channel_.channel_name());
        apply_snapshot(deadline);
    }
    drain(std::move(held), !buffered, deadline);
    if (clock_.now() > deadline)
    {
        throw catch_up_timeout{"the catch-up took more than resync_bound"};
    }

    // Step 5: confirm.
    mirror_.confirm_all();
    known_generation_ = std::move(generation);
    pending_unreadable_.clear();
    loaded_last_confirmed_.reset();
    last_confirmed_at_ = clock_.now();
    unconfirmed_since_.reset();
    record_confirmation(true);
    state_.store(sync_state::live);
}

void
status_sync::live_cycle(clock_intf::time_point& next_sweep)
{
    auto messages{
        cppcoro::sync_wait(channel_.receive(settings_.receive_wait))};
    throw_if_stopped();
    apply_and_acknowledge(std::move(messages));

    // The receive completed with no fault. Thus, the mirror is current,
    // except for a change that the channel did not deliver. The sweep
    // finds such a change.
    mirror_.confirm_all();
    last_confirmed_at_ = clock_.now();
    state_.store(sync_state::live);
    record_confirmation(false);
    if (sweep_enabled() && clock_.now() >= next_sweep)
    {
        sweep();
        next_sweep = clock_.now() + settings_.reconcile_interval;
    }
}

void
status_sync::apply_and_acknowledge(std::vector<status_change_message> messages)
{
    std::vector<std::string> receipts;
    receipts.reserve(messages.size());
    for (auto& message : messages)
    {
        try
        {
            // Each outcome means that the mirror accepted the message: it
            // applied the record, or the record is not necessary.
            cppcoro::sync_wait(mirror_.apply(std::move(message.change)));
            receipts.push_back(std::move(message.receipt));
        }
        catch (std::exception const& e)
        {
            // Do not acknowledge the message. The channel gives it again.
            sync_logger()->warn(
                "status channel {}: could not apply a message: {}",
                channel_.channel_name(),
                e.what());
        }
    }
    if (!receipts.empty())
    {
        cppcoro::sync_wait(channel_.acknowledge(std::move(receipts)));
    }
}

void
status_sync::enter_disconnected(staleness_reason reason)
{
    mirror_.mark_all_unconfirmed(reason);
    state_.store(sync_state::disconnected);
}

void
status_sync::enter_degraded(std::optional<staleness_reason> reason)
{
    if (reason)
    {
        mirror_.mark_all_unconfirmed(*reason);
    }
    state_.store(sync_state::degraded);
}

void
status_sync::handle_fault(staleness_reason reason)
{
    if (!unconfirmed_since_)
    {
        unconfirmed_since_ = clock_.now();
    }
    if (reason == staleness_reason::credentials_expired)
    {
        // Expired credentials are not a transient fault. Show the reason
        // at once, thus a front end can ask the user to log in again.
        enter_degraded(reason);
        return;
    }
    if (state_.load() == sync_state::degraded)
    {
        // Stay degraded, and keep the reason of the entries. Thus, the
        // reason credentials_expired stays visible.
        return;
    }
    enter_disconnected(reason);
    if (clock_.now() - *unconfirmed_since_ >= settings_.staleness_window)
    {
        enter_degraded(std::nullopt);
    }
}

void
status_sync::wait_backoff(clock_intf::duration backoff)
{
    auto const retry_at{clock_.now() + backoff};
    while (!stop_.load())
    {
        auto deadline{retry_at};
        if (state_.load() == sync_state::disconnected && unconfirmed_since_)
        {
            auto const degrade_at{
                *unconfirmed_since_ + settings_.staleness_window};
            if (clock_.now() >= degrade_at)
            {
                // The mirror makes the reads of non-terminal entries
                // throw by itself. The reason of the entries stays.
                enter_degraded(std::nullopt);
            }
            else
            {
                deadline = std::min(deadline, degrade_at);
            }
        }
        if (clock_.now() >= retry_at)
        {
            return;
        }
        clock_.wait_until(deadline, stop_);
    }
}

std::vector<job_id>
status_sync::next_sweep_batch()
{
    // Put the ids in ascending order, thus the cursor gives a position.
    auto ids{mirror_.tracked_non_terminal()};
    std::sort(ids.begin(), ids.end());
    if (ids.empty())
    {
        sweep_cursor_.reset();
        return ids;
    }
    auto start{ids.begin()};
    if (sweep_cursor_)
    {
        start = std::upper_bound(ids.begin(), ids.end(), *sweep_cursor_);
    }
    auto const count{std::min(ids.size(), settings_.reconcile_batch_max)};
    std::vector<job_id> batch;
    batch.reserve(count);
    auto it{start};
    while (batch.size() < count)
    {
        if (it == ids.end())
        {
            it = ids.begin();
        }
        batch.push_back(*it);
        ++it;
    }
    sweep_cursor_ = batch.back();
    return batch;
}

void
status_sync::sweep()
{
    auto batch{next_sweep_batch()};
    if (batch.empty())
    {
        return;
    }
    try
    {
        auto items{cppcoro::sync_wait(jobs_.get_records(std::move(batch)))};
        for (auto& item : items)
        {
            if (item.record)
            {
                cppcoro::sync_wait(mirror_.apply(std::move(*item.record)));
            }
        }
    }
    catch (std::exception const& e)
    {
        sync_logger()->warn(
            "status channel {}: the reconciliation sweep failed: {}",
            channel_.channel_name(),
            e.what());
    }
}

} // namespace cradle
