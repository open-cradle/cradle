#include "fake_job_store.h"

#include <chrono>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>

namespace cradle {

fake_job_store::fake_job_store(std::string name) : name_{std::move(name)}
{
}

std::string const&
fake_job_store::name() const
{
    return name_;
}

void
fake_job_store::throw_if_fault() const
{
    std::optional<job_store_fault> fault;
    {
        std::scoped_lock lock{mutex_};
        fault = fault_;
    }
    if (!fault)
    {
        return;
    }
    if (*fault == job_store_fault::credentials_expired)
    {
        throw aws_credentials_expired_error{
            fmt::format("{}: injected credential expiry", name_)};
    }
    throw aws_transport_error{
        fmt::format("{}: injected transport fault", name_)};
}

cppcoro::task<void>
fake_job_store::push_to_mirror(versioned_job_record record)
{
    local_status_mirror* mirror{nullptr};
    {
        std::scoped_lock lock{mutex_};
        mirror = mirror_;
    }
    if (mirror != nullptr)
    {
        co_await mirror->apply(std::move(record));
    }
}

void
fake_job_store::insert_run_locked(
    request_key const& key,
    versioned_job_record const& initial,
    std::string const& client)
{
    inflight_entry entry;
    entry.id = initial.record.id;
    entry.created_at = std::chrono::system_clock::now();
    entry.state = inflight_entry_state::open;
    entries_.insert_or_assign(key, entry);
    records_.insert_or_assign(initial.record.id, initial);
    trackers_[initial.record.id] = std::set<std::string>{client};
}

cppcoro::task<create_run_result>
fake_job_store::create_run(
    request_key key, versioned_job_record initial, std::string client)
{
    ++create_run_calls_;
    throw_if_fault();
    create_run_result result;
    {
        std::scoped_lock lock{mutex_};
        auto const it{entries_.find(key)};
        if (it != entries_.end())
        {
            result.outcome = create_run_outcome::exists;
            result.id = it->second.id;
            result.entry = it->second;
            co_return result;
        }
        insert_run_locked(key, initial, client);
        result.outcome = create_run_outcome::created;
        result.id = initial.record.id;
        result.entry = entries_.at(key);
    }
    co_await push_to_mirror(std::move(initial));
    co_return result;
}

cppcoro::task<bool>
fake_job_store::replace_stale_run(
    request_key key,
    job_id stale_id,
    versioned_job_record initial,
    std::string client)
{
    throw_if_fault();
    {
        std::scoped_lock lock{mutex_};
        auto const it{entries_.find(key)};
        if (it == entries_.end() || it->second.id != stale_id)
        {
            co_return false;
        }
        insert_run_locked(key, initial, client);
    }
    co_await push_to_mirror(std::move(initial));
    co_return true;
}

cppcoro::task<void>
fake_job_store::register_tracker(job_id id, std::string client)
{
    throw_if_fault();
    std::scoped_lock lock{mutex_};
    trackers_[id].insert(std::move(client));
    co_return;
}

cppcoro::task<void>
fake_job_store::unregister_tracker(job_id id, std::string client)
{
    ++unregister_tracker_calls_;
    throw_if_fault();
    std::scoped_lock lock{mutex_};
    auto const it{trackers_.find(id)};
    if (it != trackers_.end())
    {
        it->second.erase(client);
    }
    co_return;
}

cppcoro::task<detach_outcome>
fake_job_store::detach_tracker(
    job_id id, std::string client, bool cancel_if_last)
{
    throw_if_fault();
    std::optional<versioned_job_record> cancelled;
    detach_outcome outcome{detach_outcome::not_tracked};
    {
        std::scoped_lock lock{mutex_};
        auto const it{trackers_.find(id)};
        if (it == trackers_.end() || it->second.erase(client) == 0)
        {
            co_return detach_outcome::not_tracked;
        }
        if (!it->second.empty())
        {
            co_return detach_outcome::others_remain;
        }
        auto const record_it{records_.find(id)};
        if (record_it == records_.end()
            || is_terminal(record_it->second.record.status))
        {
            co_return detach_outcome::last_run_terminal;
        }
        if (!cancel_if_last)
        {
            throw std::logic_error{fmt::format(
                "{}: no detach outcome for the last tracker of a live run "
                "with no cancel",
                name_)};
        }
        auto& held{record_it->second};
        held.record.status = job_status::cancelled;
        held.version += 1;
        held.wait_reason.reset();
        cancelled = held;
        outcome = detach_outcome::last_run_cancelled;
    }
    co_await push_to_mirror(std::move(*cancelled));
    co_return outcome;
}

cppcoro::task<std::optional<versioned_job_record>>
fake_job_store::get_record(job_id id)
{
    ++get_record_calls_;
    throw_if_fault();
    co_return peek_record(id);
}

cppcoro::task<std::vector<snapshot_item>>
fake_job_store::get_records(std::vector<job_id> ids)
{
    ++get_records_calls_;
    throw_if_fault();
    std::vector<snapshot_item> items;
    items.reserve(ids.size());
    std::scoped_lock lock{mutex_};
    for (auto& id : ids)
    {
        snapshot_item item;
        auto const it{records_.find(id)};
        if (it != records_.end())
        {
            item.record = it->second;
        }
        item.id = std::move(id);
        items.push_back(std::move(item));
    }
    co_return items;
}

void
fake_job_store::set_mirror(local_status_mirror* mirror)
{
    std::scoped_lock lock{mutex_};
    mirror_ = mirror;
}

void
fake_job_store::set_fault(std::optional<job_store_fault> fault)
{
    std::scoped_lock lock{mutex_};
    fault_ = fault;
}

cppcoro::task<bool>
fake_job_store::write_status(versioned_job_record next)
{
    {
        std::scoped_lock lock{mutex_};
        auto const it{records_.find(next.record.id)};
        if (it == records_.end())
        {
            co_return false;
        }
        auto const& held{it->second};
        if (is_terminal(held.record.status)
            || next.version != held.version + 1)
        {
            co_return false;
        }
        it->second = next;
    }
    co_await push_to_mirror(std::move(next));
    co_return true;
}

std::optional<versioned_job_record>
fake_job_store::peek_record(job_id const& id) const
{
    std::scoped_lock lock{mutex_};
    auto const it{records_.find(id)};
    if (it == records_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<job_id>
fake_job_store::peek_id(request_key const& key) const
{
    std::scoped_lock lock{mutex_};
    auto const it{entries_.find(key)};
    if (it == entries_.end())
    {
        return std::nullopt;
    }
    return it->second.id;
}

bool
fake_job_store::is_tracker(job_id const& id, std::string const& client) const
{
    std::scoped_lock lock{mutex_};
    auto const it{trackers_.find(id)};
    return it != trackers_.end() && it->second.contains(client);
}

std::size_t
fake_job_store::record_count() const
{
    std::scoped_lock lock{mutex_};
    return records_.size();
}

std::size_t
fake_job_store::create_run_calls() const
{
    return create_run_calls_;
}

std::size_t
fake_job_store::get_record_calls() const
{
    return get_record_calls_;
}

std::size_t
fake_job_store::get_records_calls() const
{
    return get_records_calls_;
}

std::size_t
fake_job_store::unregister_tracker_calls() const
{
    return unregister_tracker_calls_;
}

} // namespace cradle
