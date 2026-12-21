#include <cradle/plugins/pool/aws/local_status_mirror.h>

#include <chrono>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>

namespace cradle {

namespace {

// Makes entry confirmed.
void
confirm(mirror_entry& entry)
{
    entry.confirmation = confirmation_state::confirmed;
    entry.reason = staleness_reason::none;
    entry.unconfirmed_since.reset();
}

// Makes entry unconfirmed with the given reason. An entry that is already
// unconfirmed keeps the time at which it became unconfirmed.
void
unconfirm(
    mirror_entry& entry, staleness_reason reason, clock_intf::time_point now)
{
    if (entry.confirmation != confirmation_state::unconfirmed
        || !entry.unconfirmed_since)
    {
        entry.unconfirmed_since = now;
    }
    entry.confirmation = confirmation_state::unconfirmed;
    entry.reason = reason;
}

// Returns true when the status that the client sees for entry is final:
// the status is terminal, or this client detached from the job.
bool
is_final_for_client(mirror_entry const& entry)
{
    return is_terminal(entry.applied.record.status) || entry.detached;
}

// Returns the plain record that this client sees for entry. For a detached
// entry with a non-terminal status, the status is cancelled.
job_record
client_record(mirror_entry const& entry)
{
    auto const& held{entry.applied.record};
    if (!entry.detached || is_terminal(held.status))
    {
        return held;
    }
    job_record cancelled;
    cancelled.id = held.id;
    cancelled.key = held.key;
    cancelled.pool_name = held.pool_name;
    cancelled.status = job_status::cancelled;
    return cancelled;
}

} // namespace

local_status_mirror::local_status_mirror(
    std::string name,
    authoritative_job_store_intf& jobs,
    std::chrono::seconds staleness_window,
    clock_intf& clock)
    : name_{std::move(name)},
      jobs_{jobs},
      staleness_window_{staleness_window},
      clock_{clock}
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

    // Rules 1 to 4: a tracked entry. The mirror reads no remote state.
    {
        std::scoped_lock lock{mutex_};
        auto const it{entries_.find(*id)};
        if (it != entries_.end())
        {
            co_return serialize_job_record(plain_record_locked(it->second));
        }
        if (untracked_.contains(*id))
        {
            co_return std::nullopt;
        }
    }

    // Rule 5: an id that the mirror does not track. The read occurs with
    // no lock.
    auto fetched{co_await jobs_.get_record(*id)};
    if (!fetched)
    {
        co_return std::nullopt;
    }
    std::scoped_lock lock{mutex_};
    if (untracked_.contains(*id))
    {
        co_return std::nullopt;
    }
    auto [it, inserted]{entries_.try_emplace(*id)};
    auto& entry{it->second};
    if (inserted)
    {
        // Do not take a request key that a different tracked job holds.
        ids_by_key_.try_emplace(fetched->record.key, *id);
        entry.applied = std::move(*fetched);
        confirm(entry);
    }
    else if (!entry.detached && is_later_status(entry.applied, *fetched))
    {
        // A different caller added the entry during the read.
        entry.applied = std::move(*fetched);
        confirm(entry);
    }
    co_return serialize_job_record(plain_record_locked(entry));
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
    return make_status_locked(it->second);
}

cppcoro::task<void>
local_status_mirror::track(
    versioned_job_record seed, confirmation_state confirmation)
{
    std::scoped_lock lock{mutex_};
    auto const id{seed.record.id};
    auto const key{seed.record.key};
    auto [it, inserted]{entries_.try_emplace(id)};
    auto& entry{it->second};
    if (inserted || is_later_status(entry.applied, seed))
    {
        entry.applied = std::move(seed);
    }
    if (confirmation == confirmation_state::confirmed)
    {
        confirm(entry);
    }
    else
    {
        unconfirm(entry, staleness_reason::restarted, clock_.now());
    }
    ids_by_key_.insert_or_assign(key, id);
    untracked_.erase(id);
    co_return;
}

cppcoro::task<apply_outcome>
local_status_mirror::apply(versioned_job_record next)
{
    std::scoped_lock lock{mutex_};
    auto const it{entries_.find(next.record.id)};
    if (it == entries_.end() || it->second.detached)
    {
        co_return apply_outcome::not_tracked;
    }
    auto& entry{it->second};
    if (is_terminal(entry.applied.record.status))
    {
        co_return apply_outcome::discarded_terminal;
    }
    if (!is_later_status(entry.applied, next))
    {
        co_return apply_outcome::discarded_not_later;
    }
    entry.applied = std::move(next);
    confirm(entry);
    co_return apply_outcome::applied;
}

void
local_status_mirror::mark_all_unconfirmed(staleness_reason reason)
{
    std::scoped_lock lock{mutex_};
    auto const now{clock_.now()};
    for (auto& [id, entry] : entries_)
    {
        unconfirm(entry, reason, now);
    }
}

void
local_status_mirror::confirm_all()
{
    std::scoped_lock lock{mutex_};
    for (auto& [id, entry] : entries_)
    {
        confirm(entry);
    }
}

std::vector<job_id>
local_status_mirror::tracked_non_terminal() const
{
    std::scoped_lock lock{mutex_};
    std::vector<job_id> ids;
    for (auto const& [id, entry] : entries_)
    {
        if (!is_final_for_client(entry))
        {
            ids.push_back(id);
        }
    }
    return ids;
}

void
local_status_mirror::untrack(job_id const& id)
{
    std::scoped_lock lock{mutex_};
    untracked_.insert(id);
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

job_record
local_status_mirror::plain_record_locked(mirror_entry const& entry) const
{
    if (is_stale_locked(entry))
    {
        auto const& id{entry.applied.record.id};
        if (entry.reason == staleness_reason::credentials_expired)
        {
            throw aws_credentials_expired_error{fmt::format(
                "{}: the credentials expired, and the status of job {} is "
                "not confirmed for {} s or more",
                name_,
                id,
                staleness_window_.count())};
        }
        throw aws_status_stale_error{fmt::format(
            "{}: the status of job {} is not confirmed for {} s or more",
            name_,
            id,
            staleness_window_.count())};
    }
    return client_record(entry);
}

bool
local_status_mirror::is_stale_locked(mirror_entry const& entry) const
{
    if (is_final_for_client(entry)
        || entry.confirmation != confirmation_state::unconfirmed
        || !entry.unconfirmed_since)
    {
        return false;
    }
    return clock_.now() - *entry.unconfirmed_since >= staleness_window_;
}

pool_job_status
local_status_mirror::make_status_locked(mirror_entry const& entry) const
{
    auto const& versioned{entry.applied};
    auto const record{client_record(entry)};
    pool_job_status status;
    status.id = record.id;
    status.key = record.key;
    status.status = record.status;
    status.attempt = versioned.attempt;
    if (record.status == job_status::queued)
    {
        status.wait_reason = versioned.wait_reason;
    }
    if (entry.confirmation == confirmation_state::confirmed)
    {
        status.confidence = status_confidence::confirmed;
        status.reason = staleness_reason::none;
    }
    else
    {
        status.confidence = is_stale_locked(entry)
                                ? status_confidence::unknown
                                : status_confidence::possibly_stale;
        status.reason = entry.reason;
    }
    if (record.status == job_status::failed)
    {
        status.error = record.error;
    }
    return status;
}

} // namespace cradle
