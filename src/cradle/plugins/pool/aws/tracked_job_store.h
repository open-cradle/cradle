#ifndef CRADLE_PLUGINS_POOL_AWS_TRACKED_JOB_STORE_H
#define CRADLE_PLUGINS_POOL_AWS_TRACKED_JOB_STORE_H

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <cppcoro/async_mutex.hpp>
#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

class mutable_store_intf;

// One job in the persisted list of tracked jobs.
struct tracked_job
{
    job_id id;
    request_key key;
};

// The persisted form of one mirror entry. The confirmation state is not
// part of it: on load, each non-terminal entry is unconfirmed.
struct persisted_entry
{
    // The latest record that the mirror applied. Its version is the latest
    // applied position in the status order.
    versioned_job_record applied;
    request_key key;
    // True after this client cancelled the job and thus detached from it.
    bool detached{false};
};

// The result of a load at start.
struct loaded_state
{
    // The listed entries that passed the integrity check.
    std::vector<persisted_entry> entries;
    // The listed jobs whose entry is absent or did not pass the check.
    std::vector<tracked_job> unreadable;
    // The last channel generation that record_confirmation() persisted.
    std::optional<std::string> channel_generation;
    // The time of the last confirmation that record_confirmation()
    // persisted.
    std::optional<std::chrono::system_clock::time_point> last_confirmed;
};

// Returns the key of the persisted entry of a job.
std::string
tracked_job_entry_key(std::string const& pool_name, job_id const& id);

// Returns the key of one of the two index slots. The value of slot must be
// 0 (slot A) or 1 (slot B).
std::string
tracked_job_index_key(std::string const& pool_name, int slot);

// Returns the key of the persisted channel state.
std::string
tracked_job_channel_key(std::string const& pool_name);

// Persists the entries of the local status mirror and the list of tracked
// jobs in a durable mutable store. The store holds no credentials and no
// result content.
//
// The layout has these values, for a pool POOL:
// - "aws_mirror/POOL/entry/JOB_ID": one persisted entry.
// - "aws_mirror/POOL/index/A" and "aws_mirror/POOL/index/B": two slots of
//   the index. An index holds a sequence number and the list of tracked
//   jobs.
// - "aws_mirror/POOL/channel": the channel generation and the time of the
//   last confirmation.
// Each value holds a format tag and an integrity check value.
//
// The store obeys these rules for crash consistency:
// - Each value is one put. The check value finds a torn put.
// - A write of a new job puts the entry first, then the index. An entry
//   with no index line is harmless. An index line with no intact entry
//   loads as unreadable.
// - A write of the index goes to the slot that does not hold the latest
//   intact index. The load takes the intact slot with the higher sequence
//   number. Thus, a torn index write loses only the last change.
// - A value that is absent, torn, or not valid never loads as a value.
// The mirror applies the remaining rule: on load, each non-terminal entry
// is unconfirmed.
//
// All members are safe to call from more than one coroutine. The members
// run one at a time.
class tracked_job_store
{
 public:
    // Makes a store that keeps its values in durable, under keys for
    // pool_name. The store does not own durable. The caller must keep it
    // valid for the life of the store.
    tracked_job_store(mutable_store_intf& durable, std::string pool_name);

    // Returns the pool name of this store.
    std::string const&
    pool_name() const;

    // Reads the persisted state. Takes the intact index slot with the
    // higher sequence number, and reads the entry of each listed job. An
    // entry that is absent, that does not pass the check, or whose job id
    // or request key is different from the index line, goes to
    // loaded_state::unreadable. When no index slot is intact, the list is
    // empty. The listed jobs, also the unreadable jobs, stay in the list
    // for the next index write. Throws when the durable store throws.
    cppcoro::task<loaded_state>
    load();

    // Starts to persist a tracked job. Puts the entry first. Then, when the
    // index does not list the job, or when the durable index is unknown,
    // writes the index with the job in it. When a put throws, the list
    // does not change, and this member throws the error.
    cppcoro::task<void>
    add(persisted_entry entry);

    // Puts the entry of a listed job again. When the index does not list
    // the job, does nothing. Throws when the put throws.
    cppcoro::task<void>
    update(persisted_entry entry);

    // Removes a job from the list, and writes the index. The entry value
    // stays as harmless garbage. When the index does not list the job and
    // the durable index is known, does nothing. When the durable index is
    // unknown, writes the index without the job also when the list does
    // not hold the job. When the put throws, the list does not change, and
    // this member throws the error.
    cppcoro::task<void>
    remove(job_id id);

    // Persists the channel generation and the time of the last
    // confirmation. The caller must limit the rate of these calls. Throws
    // when the put throws.
    cppcoro::task<void>
    record_confirmation(
        std::string channel_generation,
        std::chrono::system_clock::time_point at);

    // Returns the jobs that the current index lists. When no member read
    // the index yet, the result is empty.
    std::vector<tracked_job>
    tracked() const;

 private:
    // Reads the index slots one time, before the first change of the list.
    // The caller must hold mutex_.
    cppcoro::task<void>
    ensure_index_loaded_locked();

    // Reads both index slots and sets the list from the winner. The caller
    // must hold mutex_.
    cppcoro::task<void>
    read_index_locked();

    // Writes list to the slot that does not hold the latest intact index,
    // with the next sequence number. Changes list_ only after the put
    // returns. When the put throws, sets index_unknown_. The caller must
    // hold mutex_.
    cppcoro::task<void>
    write_index_locked(std::vector<tracked_job> list);

    mutable_store_intf& durable_;
    std::string const pool_name_;

    // Makes the members run one at a time.
    cppcoro::async_mutex mutex_;

    // True after the first read of the index slots.
    bool index_loaded_{false};

    // Locks list_ for tracked(). A member that changes list_ also holds
    // mutex_.
    mutable std::mutex list_mutex_;

    // The list of the latest index that this store read or wrote.
    std::vector<tracked_job> list_;

    // The highest sequence number that this store read or wrote.
    std::uint64_t sequence_{0};

    // The slot (0 or 1) that holds the latest intact index, or -1 when no
    // slot holds one.
    int winner_slot_{-1};

    // True after an index put threw. The put can have landed, can be
    // torn, or can have not landed, thus the durable index can be
    // different from list_. A successful index write sets it to false.
    bool index_unknown_{false};
};

} // namespace cradle

#endif
