#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_KEY_CONVENTIONS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_KEY_CONVENTIONS_H

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

// Returns "jobs_by_key/" + key. This key names the in-flight run of a
// request key in the authoritative job store.
inline std::string
inflight_index_key(request_key const& key)
{
    return "jobs_by_key/" + key;
}

// Returns "watchers/" + id. This key names the tracker list of a job in the
// authoritative job store.
inline std::string
tracker_list_key(job_id const& id)
{
    return "watchers/" + id;
}

// The state of an in-flight entry.
enum class inflight_entry_state : std::uint8_t
{
    open = 0,
    // Only the closing race option uses this state.
    closing = 1
};

// The value under inflight_index_key.
struct inflight_entry
{
    job_id id;
    std::chrono::system_clock::time_point created_at;
    inflight_entry_state state{inflight_entry_state::open};
};

// The outcome of the stale-entry rule for an in-flight entry.
enum class inflight_verdict : std::uint8_t
{
    // A submitter can attach to the run of the entry.
    live = 0,
    // A submitter must not attach. It replaces the run with a new run.
    stale = 1
};

// Applies the stale-entry rule to entry. record is the record of the job
// of entry, from a strongly consistent read, or std::nullopt when the
// record is absent. now is the wall-clock time of the caller. The entry is
// stale when one of these conditions is true:
// 1. The record status is failed or cancelled.
// 2. The record is absent, and now - entry.created_at is more than
//    record_grace_period.
// 3. The entry state is closing.
// 4. stale_after has a value, the record status is not terminal, and
//    now - entry.created_at is more than stale_after.
// Otherwise, the entry is live. A succeeded record is live. A requeue does
// not make an entry stale. The final rule is an open item (OI-6).
inline inflight_verdict
classify_inflight_entry(
    inflight_entry const& entry,
    std::optional<versioned_job_record> const& record,
    std::chrono::system_clock::time_point now,
    std::chrono::seconds record_grace_period,
    std::optional<std::chrono::hours> stale_after)
{
    auto const age{now - entry.created_at};
    if (entry.state == inflight_entry_state::closing)
    {
        return inflight_verdict::stale;
    }
    if (!record)
    {
        return age > record_grace_period ? inflight_verdict::stale
                                         : inflight_verdict::live;
    }
    auto const status{record->record.status};
    if (status == job_status::failed || status == job_status::cancelled)
    {
        return inflight_verdict::stale;
    }
    if (stale_after && !is_terminal(status) && age > *stale_after)
    {
        return inflight_verdict::stale;
    }
    return inflight_verdict::live;
}

} // namespace cradle

#endif
