#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_KEY_CONVENTIONS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_KEY_CONVENTIONS_H

#include <chrono>
#include <cstdint>
#include <string>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>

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

} // namespace cradle

#endif
