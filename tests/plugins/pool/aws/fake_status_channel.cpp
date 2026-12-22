#include "fake_status_channel.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <cradle/plugins/pool/aws/aws_pool_errors.h>

namespace cradle {

namespace {

// The longest wait of one receive. The AWS-side channel has the same limit.
constexpr std::chrono::seconds max_receive_wait{20};

// A handle that a pool owns. It forwards each call to a channel of the hub.
// The handle and the hub share the ownership of the channel.
class channel_handle : public status_channel_intf
{
 public:
    explicit channel_handle(std::shared_ptr<fake_status_channel> channel)
        : channel_{std::move(channel)}
    {
    }

    std::string const&
    channel_name() const override
    {
        return channel_->channel_name();
    }

    cppcoro::task<std::vector<status_change_message>>
    receive(std::chrono::seconds max_wait) override
    {
        return channel_->receive(max_wait);
    }

    cppcoro::task<void>
    acknowledge(std::vector<std::string> receipts) override
    {
        return channel_->acknowledge(std::move(receipts));
    }

    cppcoro::task<std::string>
    generation() override
    {
        return channel_->generation();
    }

    void
    interrupt() override
    {
        channel_->interrupt();
    }

 private:
    std::shared_ptr<fake_status_channel> channel_;
};

} // namespace

fake_status_channel::fake_status_channel(
    std::string name,
    test_clock& clock,
    std::chrono::seconds visibility_timeout)
    : name_{std::move(name)},
      clock_{clock},
      visibility_timeout_{
          std::chrono::duration_cast<test_clock::duration>(visibility_timeout)}
{
}

std::string const&
fake_status_channel::channel_name() const
{
    return name_;
}

void
fake_status_channel::throw_if_fault_locked() const
{
    if (absent_)
    {
        throw status_channel_lost_error{
            fmt::format("{}: the channel is absent", name_)};
    }
    if (fault_ == fault_kind::credentials_expired)
    {
        throw aws_credentials_expired_error{
            fmt::format("{}: injected credential expiry", name_)};
    }
    if (fault_ == fault_kind::transport)
    {
        throw aws_transport_error{
            fmt::format("{}: injected disconnect", name_)};
    }
}

void
fake_status_channel::enqueue_locked(versioned_job_record change)
{
    status_change_message message;
    message.change = std::move(change);
    message.receipt = fmt::format("{}/receipt-{}", name_, ++next_receipt_);
    queue_.push_back(std::move(message));
}

void
fake_status_channel::restore_visible_locked()
{
    auto const now{clock_.now()};
    for (auto it{in_flight_.begin()}; it != in_flight_.end();)
    {
        if (it->second.visible_at <= now)
        {
            queue_.push_back(std::move(it->second.message));
            it = in_flight_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void
fake_status_channel::wake_receiver()
{
    wake_.store(true);
    clock_.wake_all();
    changed_.notify_all();
}

cppcoro::task<std::vector<status_change_message>>
fake_status_channel::receive(std::chrono::seconds max_wait)
{
    if (max_wait.count() < 0 || max_wait > max_receive_wait)
    {
        throw std::invalid_argument{fmt::format(
            "{}: max_wait is {} s; the value must be in the range 0 to {} s",
            name_,
            max_wait.count(),
            max_receive_wait.count())};
    }
    auto const deadline{
        clock_.now()
        + std::chrono::duration_cast<test_clock::duration>(max_wait)};
    {
        std::scoped_lock lock{mutex_};
        ++receive_calls_;
    }
    changed_.notify_all();

    std::vector<status_change_message> result;
    for (;;)
    {
        {
            std::scoped_lock lock{mutex_};
            waiting_ = false;
            throw_if_fault_locked();
            restore_visible_locked();
            if (!queue_.empty())
            {
                auto const visible_at{clock_.now() + visibility_timeout_};
                while (!queue_.empty())
                {
                    auto message{std::move(queue_.front())};
                    queue_.pop_front();
                    delivered_changes_.push_back(message.change);
                    result.push_back(message);
                    auto const receipt{message.receipt};
                    in_flight_.insert_or_assign(
                        receipt, held_message{std::move(message), visible_at});
                }
                delivered_ += result.size();
                break;
            }
            if (interrupted_)
            {
                interrupted_ = false;
                break;
            }
            if (clock_.now() >= deadline)
            {
                break;
            }
            // A change of the state after this point sets wake_ again.
            wake_.store(false);
            waiting_ = true;
        }
        changed_.notify_all();
        clock_.wait_until(deadline, wake_);
    }
    changed_.notify_all();
    co_return result;
}

cppcoro::task<void>
fake_status_channel::acknowledge(std::vector<std::string> receipts)
{
    {
        std::scoped_lock lock{mutex_};
        throw_if_fault_locked();
        for (auto const& receipt : receipts)
        {
            acknowledged_ += in_flight_.erase(receipt);
        }
    }
    changed_.notify_all();
    co_return;
}

cppcoro::task<std::string>
fake_status_channel::generation()
{
    std::scoped_lock lock{mutex_};
    if (absent_)
    {
        throw status_channel_lost_error{
            fmt::format("{}: the channel is absent", name_)};
    }
    co_return fmt::format("{}/generation-{}", name_, generation_);
}

void
fake_status_channel::interrupt()
{
    {
        std::scoped_lock lock{mutex_};
        interrupted_ = true;
    }
    wake_receiver();
}

void
fake_status_channel::send(versioned_job_record change)
{
    {
        std::scoped_lock lock{mutex_};
        if (absent_)
        {
            ++dropped_;
            return;
        }
        if (drop_left_ > 0)
        {
            --drop_left_;
            ++dropped_;
            return;
        }
        std::size_t copies{1};
        if (duplicate_left_ > 0)
        {
            --duplicate_left_;
            copies = 2;
        }
        for (std::size_t i = 0; i < copies; ++i)
        {
            if (reorder_size_ > 1)
            {
                reorder_buffer_.push_back(change);
            }
            else
            {
                enqueue_locked(change);
            }
        }
        if (reorder_size_ > 1 && reorder_buffer_.size() >= reorder_size_)
        {
            for (auto it{reorder_buffer_.rbegin()};
                 it != reorder_buffer_.rend();
                 ++it)
            {
                enqueue_locked(std::move(*it));
            }
            reorder_buffer_.clear();
            reorder_size_ = 0;
        }
    }
    wake_receiver();
}

void
fake_status_channel::drop_next(std::size_t n)
{
    std::scoped_lock lock{mutex_};
    drop_left_ = n;
}

void
fake_status_channel::duplicate_next(std::size_t n)
{
    std::scoped_lock lock{mutex_};
    duplicate_left_ = n;
}

void
fake_status_channel::reorder_window(std::size_t n)
{
    {
        std::scoped_lock lock{mutex_};
        reorder_size_ = n;
        if (n > 1)
        {
            return;
        }
        for (auto& change : reorder_buffer_)
        {
            enqueue_locked(std::move(change));
        }
        reorder_buffer_.clear();
    }
    wake_receiver();
}

void
fake_status_channel::disconnect()
{
    {
        std::scoped_lock lock{mutex_};
        fault_ = fault_kind::transport;
    }
    wake_receiver();
}

void
fake_status_channel::expire_credentials()
{
    {
        std::scoped_lock lock{mutex_};
        fault_ = fault_kind::credentials_expired;
    }
    wake_receiver();
}

void
fake_status_channel::reconnect()
{
    {
        std::scoped_lock lock{mutex_};
        fault_ = fault_kind::none;
    }
    wake_receiver();
}

void
fake_status_channel::recreate()
{
    {
        std::scoped_lock lock{mutex_};
        ++generation_;
        queue_.clear();
        reorder_buffer_.clear();
        in_flight_.clear();
        absent_ = false;
    }
    wake_receiver();
}

void
fake_status_channel::remove()
{
    {
        std::scoped_lock lock{mutex_};
        absent_ = true;
    }
    wake_receiver();
}

std::size_t
fake_status_channel::receive_calls() const
{
    std::scoped_lock lock{mutex_};
    return receive_calls_;
}

std::size_t
fake_status_channel::delivered_count() const
{
    std::scoped_lock lock{mutex_};
    return delivered_;
}

std::vector<versioned_job_record>
fake_status_channel::delivered_changes() const
{
    std::scoped_lock lock{mutex_};
    return delivered_changes_;
}

std::size_t
fake_status_channel::acknowledged_count() const
{
    std::scoped_lock lock{mutex_};
    return acknowledged_;
}

std::size_t
fake_status_channel::dropped_count() const
{
    std::scoped_lock lock{mutex_};
    return dropped_;
}

std::size_t
fake_status_channel::pending() const
{
    std::scoped_lock lock{mutex_};
    return queue_.size() + reorder_buffer_.size() + in_flight_.size();
}

bool
fake_status_channel::wait_for_receive_calls(
    std::size_t n, std::chrono::milliseconds limit) const
{
    std::unique_lock lock{mutex_};
    return changed_.wait_for(lock, limit, [&] { return receive_calls_ >= n; });
}

std::size_t
fake_status_channel::wait_for_idle_receive(
    std::chrono::milliseconds limit) const
{
    std::unique_lock lock{mutex_};
    bool const idle{changed_.wait_for(lock, limit, [&] {
        return waiting_ && queue_.empty() && reorder_buffer_.empty()
               && in_flight_.empty();
    })};
    return idle ? receive_calls_ : 0;
}

fake_channel_hub::fake_channel_hub(test_clock& clock, std::string prefix)
    : clock_{clock}, prefix_{std::move(prefix)}
{
}

std::shared_ptr<fake_status_channel>
fake_channel_hub::shared_channel_for(std::string const& client_id)
{
    std::scoped_lock lock{mutex_};
    auto& channel{channels_[client_id]};
    if (!channel)
    {
        channel = std::make_shared<fake_status_channel>(
            prefix_ + client_id, clock_);
    }
    return channel;
}

fake_status_channel&
fake_channel_hub::channel_for(std::string const& client_id)
{
    return *shared_channel_for(client_id);
}

std::unique_ptr<status_channel_intf>
fake_channel_hub::open_channel(std::string const& channel_name)
{
    if (channel_name.size() <= prefix_.size()
        || channel_name.compare(0, prefix_.size(), prefix_) != 0)
    {
        throw std::invalid_argument{fmt::format(
            "fake_channel_hub: the channel name \"{}\" does not start with "
            "the prefix \"{}\"",
            channel_name,
            prefix_)};
    }
    return std::make_unique<channel_handle>(
        shared_channel_for(channel_name.substr(prefix_.size())));
}

void
fake_channel_hub::fan_out(
    versioned_job_record const& change, std::set<std::string> const& trackers)
{
    for (auto const& client : trackers)
    {
        shared_channel_for(client)->send(change);
    }
}

std::string const&
fake_channel_hub::prefix() const
{
    return prefix_;
}

} // namespace cradle
