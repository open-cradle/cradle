#include <cradle/plugins/pool/aws/status_sync.h>

#include <algorithm>
#include <chrono>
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
#include <fmt/format.h>
#include <spdlog/spdlog.h>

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
    clock_intf& clock,
    status_sync_settings settings)
    : mirror_{mirror},
      channel_{channel},
      jobs_{jobs},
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
    stop_.store(false);
    state_.store(sync_state::live);
    thread_ = std::thread{[this] { run(); }};
}

cppcoro::task<void>
status_sync::shutdown()
{
    stop_thread();
    co_return;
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
status_sync::run()
{
    try
    {
        clock_intf::duration backoff{initial_backoff};
        auto next_sweep{clock_.now() + settings_.reconcile_interval};
        while (!stop_.load())
        {
            std::optional<staleness_reason> fault;
            try
            {
                auto messages{cppcoro::sync_wait(
                    channel_.receive(settings_.receive_wait))};
                if (stop_.load())
                {
                    // Do not apply or acknowledge after a stop request.
                    // The channel gives the messages again later.
                    break;
                }
                apply_and_acknowledge(std::move(messages));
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
                    "status channel {}: the receive failed: {}",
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
                enter_disconnected(*fault);
                clock_.wait_until(clock_.now() + backoff, stop_);
                backoff = std::min<clock_intf::duration>(
                    backoff * 2, settings_.retry_backoff_cap);
                continue;
            }

            // The receive completed with no fault. Thus, the mirror is
            // current, except for a change that the channel did not
            // deliver. The sweep finds such a change.
            mirror_.confirm_all();
            state_.store(sync_state::live);
            backoff = initial_backoff;
            if (sweep_enabled() && clock_.now() >= next_sweep)
            {
                sweep();
                next_sweep = clock_.now() + settings_.reconcile_interval;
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
