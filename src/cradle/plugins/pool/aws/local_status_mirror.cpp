#include <cradle/plugins/pool/aws/local_status_mirror.h>

#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include <cradle/inner/pool/job_record.h>

namespace cradle {

namespace {

// Converts an entry to the status view of one job.
pool_job_status
make_pool_job_status(mirror_entry const& entry)
{
    auto const& versioned{entry.applied};
    pool_job_status status;
    status.id = versioned.record.id;
    status.key = versioned.record.key;
    status.status = versioned.record.status;
    status.attempt = versioned.attempt;
    status.wait_reason = versioned.wait_reason;
    if (entry.confirmation == confirmation_state::confirmed)
    {
        status.confidence = status_confidence::confirmed;
        status.reason = staleness_reason::none;
    }
    else
    {
        // This form of the mirror has no staleness window. Thus, an
        // unconfirmed entry is possibly stale, and never unknown.
        status.confidence = status_confidence::possibly_stale;
        status.reason = entry.reason;
    }
    if (versioned.record.status == job_status::failed)
    {
        status.error = versioned.record.error;
    }
    return status;
}

} // namespace

local_status_mirror::local_status_mirror(std::string name)
    : name_{std::move(name)}
{
}

std::string const&
local_status_mirror::name() const
{
    return name_;
}

cppcoro::task<void>
local_status_mirror::put(std::string key, mutable_value)
{
    throw std::logic_error{
        "local_status_mirror does not accept put (key " + key + ")"};
    co_return;
}

cppcoro::task<std::optional<mutable_value>>
local_status_mirror::get(std::string key)
{
    auto const id{job_id_from_key(key)};
    if (!id)
    {
        co_return std::nullopt;
    }
    std::optional<job_record> record;
    {
        std::scoped_lock lock{mutex_};
        auto const it{entries_.find(*id)};
        if (it != entries_.end())
        {
            record = it->second.applied.record;
        }
    }
    if (!record)
    {
        co_return std::nullopt;
    }
    co_return serialize_job_record(*record);
}

cppcoro::task<bool>
local_status_mirror::exists(std::string key)
{
    auto const id{job_id_from_key(key)};
    if (!id)
    {
        co_return false;
    }
    std::scoped_lock lock{mutex_};
    co_return entries_.contains(*id);
}

std::optional<pool_job_status>
local_status_mirror::find_job_status(request_key const& key) const
{
    std::scoped_lock lock{mutex_};
    auto const id_it{ids_by_key_.find(key)};
    if (id_it == ids_by_key_.end())
    {
        return std::nullopt;
    }
    auto const it{entries_.find(id_it->second)};
    if (it == entries_.end())
    {
        return std::nullopt;
    }
    return make_pool_job_status(it->second);
}

cppcoro::task<void>
local_status_mirror::track(
    versioned_job_record seed, confirmation_state confirmation)
{
    std::scoped_lock lock{mutex_};
    auto const id{seed.record.id};
    auto const key{seed.record.key};
    auto const it{entries_.find(id)};
    if (it != entries_.end() && it->second.applied.version >= seed.version)
    {
        it->second.confirmation = confirmation;
    }
    else
    {
        mirror_entry entry;
        entry.applied = std::move(seed);
        entry.confirmation = confirmation;
        entries_.insert_or_assign(id, std::move(entry));
    }
    auto& held{entries_.at(id)};
    held.reason = confirmation == confirmation_state::confirmed
                      ? staleness_reason::none
                      : staleness_reason::restarted;
    ids_by_key_.insert_or_assign(key, id);
    co_return;
}

cppcoro::task<apply_outcome>
local_status_mirror::apply(versioned_job_record next)
{
    std::scoped_lock lock{mutex_};
    auto const it{entries_.find(next.record.id)};
    if (it == entries_.end())
    {
        co_return apply_outcome::not_tracked;
    }
    auto& entry{it->second};
    if (is_terminal(entry.applied.record.status))
    {
        co_return apply_outcome::discarded_terminal;
    }
    if (next.version <= entry.applied.version)
    {
        co_return apply_outcome::discarded_not_later;
    }
    entry.applied = std::move(next);
    entry.confirmation = confirmation_state::confirmed;
    entry.reason = staleness_reason::none;
    co_return apply_outcome::applied;
}

void
local_status_mirror::untrack(job_id const& id)
{
    std::scoped_lock lock{mutex_};
    auto const it{entries_.find(id)};
    if (it == entries_.end())
    {
        return;
    }
    auto const key_it{ids_by_key_.find(it->second.applied.record.key)};
    if (key_it != ids_by_key_.end() && key_it->second == id)
    {
        ids_by_key_.erase(key_it);
    }
    entries_.erase(it);
}

std::optional<job_id>
local_status_mirror::job_id_from_key(std::string const& key)
{
    // job_record_key gives the prefix for an empty id.
    static std::string const prefix{job_record_key(job_id{})};
    if (key.size() <= prefix.size() || !key.starts_with(prefix))
    {
        return std::nullopt;
    }
    return key.substr(prefix.size());
}

} // namespace cradle
