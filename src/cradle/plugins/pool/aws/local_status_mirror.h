#ifndef CRADLE_PLUGINS_POOL_AWS_LOCAL_STATUS_MIRROR_H
#define CRADLE_PLUGINS_POOL_AWS_LOCAL_STATUS_MIRROR_H

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <cppcoro/async_mutex.hpp>
#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

class authoritative_job_store_intf;

// Tells if the client can confirm that an entry is current.
enum class confirmation_state : std::uint8_t
{
    confirmed = 0,
    unconfirmed = 1
};

// One tracked job in the mirror.
struct mirror_entry
{
    // The latest record that the mirror applied.
    versioned_job_record applied;
    confirmation_state confirmation{confirmation_state::unconfirmed};
    // Why the entry is not confirmed. The value is none when the entry is
    // confirmed.
    staleness_reason reason{staleness_reason::restarted};
    // The time at which the entry became unconfirmed. Empty when the entry
    // is confirmed.
    std::optional<clock_intf::time_point> unconfirmed_since;
    // True after this client cancelled the job and thus detached from it.
    // The run can continue for other clients.
    bool detached{false};
    // True when a catch-up found no authoritative record for the job, and
    // the action cache had no result for its request key. The job is then
    // lost, and get() throws job_record_lost_error for it. This flag is
    // not persisted.
    bool lost{false};
};

// The outcome of the application of one record to the mirror.
enum class apply_outcome : std::uint8_t
{
    // The mirror holds the new record.
    applied = 0,
    // The version of the new record is not higher than the held version.
    // An example is a duplicate.
    discarded_not_later = 1,
    // The held status is terminal. A terminal status does not change.
    discarded_terminal = 2,
    // The mirror does not track the job, or this client detached from it.
    not_tracked = 3
};

// The local status view of the AWS pool. The pool gives the mirror from
// mutable_store(), thus the orchestrator reads job status from local state.
// The mirror holds one entry for each tracked job. It holds no credentials
// and no result content.
//
// The mirror reads the authoritative job store only for a job that it does
// not track (see get()). For a tracked job, it reads no remote state.
//
// All members are safe to call from more than one thread.
class local_status_mirror : public mutable_store_intf,
                            public pool_job_status_view_intf
{
 public:
    // Makes an empty mirror that persists its entries through persistence.
    // The mirror reads a job that it does not track from jobs. A
    // non-terminal entry that stays unconfirmed for staleness_window or
    // longer is stale. The mirror gets the time from clock. The mirror does
    // not own persistence, jobs, or clock. The caller must keep them valid
    // for the life of the mirror. The constructor reads no persisted state.
    // Call load() for that.
    local_status_mirror(
        std::string name,
        tracked_job_store& persistence,
        authoritative_job_store_intf& jobs,
        std::chrono::seconds staleness_window,
        clock_intf& clock);

    // Makes an empty mirror as the constructor above does, but on a
    // tracked_job_store that the mirror owns. That store keeps its values
    // in an owned memory store, thus the values are not durable. Only a
    // test can use this form.
    local_status_mirror(
        std::string name,
        authoritative_job_store_intf& jobs,
        std::chrono::seconds staleness_window,
        clock_intf& clock);

    // Returns the name of this mirror instance.
    std::string const&
    name() const override;

    // The orchestrator does not write to the mirror. This member always
    // throws std::logic_error. The mirror changes only through the members
    // below.
    cppcoro::task<void>
    put(std::string key, mutable_value value) override;

    // For a key "jobs/JOB_ID", gives the plain record of the job, encoded
    // with serialize_job_record. The rules are:
    // 0. A lost entry (see mark_lost()): throws job_record_lost_error.
    // 1. A tracked entry with a terminal status: returns the record. A
    //    terminal status stays valid while the entry is unconfirmed.
    // 2. A detached entry with a non-terminal status: returns the record
    //    with the status cancelled.
    // 3. A non-terminal entry that is confirmed, or that is unconfirmed for
    //    less than the staleness window: returns the record.
    // 4. A non-terminal entry that is unconfirmed for the staleness window
    //    or longer: throws aws_credentials_expired_error when the reason is
    //    credentials_expired. Otherwise, throws aws_status_stale_error.
    // 5. An id that the mirror does not track: reads the record from the
    //    authoritative job store one time. When the record is there, adds
    //    it as a confirmed entry and returns it. When the record is not
    //    there, returns std::nullopt. An id that untrack() removed is an
    //    exception: the mirror does not read it, and returns std::nullopt.
    // For each other key, returns std::nullopt.
    // Throws the error of the job store when the read of rule 5 fails.
    cppcoro::task<std::optional<mutable_value>>
    get(std::string key) override;

    // Returns true only for a key "jobs/JOB_ID" of a tracked job. Reads only
    // local state.
    cppcoro::task<bool>
    exists(std::string key) override;

    // Returns the status of the tracked job for this request key, or
    // std::nullopt when the mirror tracks no job for the key. Reads only
    // local state. The confidence is:
    // - confirmed, with the reason none, for a confirmed entry.
    // - possibly_stale, with the reason of the entry, for an unconfirmed
    //   entry with a terminal status, or for an unconfirmed entry that is
    //   inside the staleness window.
    // - unknown, with the reason of the entry, for a non-terminal entry
    //   that is unconfirmed for the staleness window or longer.
    // For a detached entry with a non-terminal status, the status is
    // cancelled. For a lost entry, the confidence is unknown, with the
    // reason of the entry, and the status is the held status.
    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override;

    // Starts to track the job of seed, with the given confirmation state.
    // When the mirror already tracks the job at the same or a higher
    // version, the held record stays, and only the confirmation state
    // changes. An unconfirmed entry gets the reason restarted. The entry is
    // not lost after this call.
    // Persists the entry and adds the job to the persisted list before the
    // mirror changes. When the persistence throws, the mirror does not
    // change, and this member throws the error.
    cppcoro::task<void>
    track(versioned_job_record seed, confirmation_state confirmation);

    // Does the same as track(), and also clears the detached flag of the
    // entry. Thus, after this call, the mirror applies records for the job
    // again, and get() gives the held status. The pool calls this member
    // when this client attaches to a live run again after a cancel. The
    // caller must add the tracker entry of this client before this call.
    cppcoro::task<void>
    rejoin(versioned_job_record seed, confirmation_state confirmation);

    // Marks the entry of a tracked job as detached. This client cancelled
    // the job. After this call:
    // - get() gives the status cancelled when the held status is not
    //   terminal. A held terminal status stays.
    // - apply() gives not_tracked for the job.
    // When the mirror does not track the job, or the entry is already
    // detached, this member does nothing. Persists the entry when the
    // persisted list holds the job. The memory entry becomes detached also
    // when the persistence throws. Then this member throws the error.
    cppcoro::task<void>
    detach(job_id id);

    // Applies a record that a writer of the authoritative store wrote. The
    // mirror applies next only when it tracks the job, this client did not
    // detach from the job, and is_later_status(held, next) is true. An
    // applied record makes the entry confirmed, and not lost.
    // Persists the new entry before the mirror changes. When the
    // persistence throws, the mirror does not change, and this member
    // throws the error. The persistence does not write an entry that the
    // persisted list does not hold, for example an entry that get() added.
    cppcoro::task<apply_outcome>
    apply(versioned_job_record next);

    // Makes each confirmed entry unconfirmed, with the given reason, from
    // the current time. An entry that is already unconfirmed gets the new
    // reason, but keeps the time at which it became unconfirmed. Entries
    // with a terminal status change too, but they stay valid.
    void
    mark_all_unconfirmed(staleness_reason reason);

    // Makes each entry confirmed.
    void
    confirm_all();

    // Returns the ids of the tracked jobs whose status is not terminal,
    // from which this client did not detach, and that are not lost.
    std::vector<job_id>
    tracked_non_terminal() const;

    // Returns the ids of tracked_non_terminal() whose entry is
    // unconfirmed.
    std::vector<job_id>
    unconfirmed_non_terminal() const;

    // Returns a copy of the entry of the job, or std::nullopt when the
    // mirror does not track the job.
    std::optional<mirror_entry>
    find_entry(job_id const& id) const;

    // Marks the entry of a tracked job as lost. After this call, get()
    // throws job_record_lost_error for the job, until a later record is
    // applied or tracked. An entry with a terminal status, or a detached
    // entry, does not change. When the mirror does not track the job, this
    // member does nothing. This member changes only the memory state.
    void
    mark_lost(job_id const& id);

    // Returns the persistence of this mirror.
    tracked_job_store&
    persistence();

    // Stops to track the job and removes its entry. After this call, get()
    // does not read the job from the authoritative job store, until a
    // track() of the job. This member changes only the memory state. The
    // persisted list keeps the job. Use forget() to remove the job from the
    // persisted list too.
    void
    untrack(job_id const& id);

    // Does the same as untrack(), then removes the job from the persisted
    // list. The pool uses this member to clean up after a failure in
    // submit. The memory entry is removed also when the persistence throws.
    // Then this member throws the error.
    cppcoro::task<void>
    forget(job_id id);

    // Reloads the persisted entries, and returns the persisted state. Call
    // this member at start, before the first track(). For each intact
    // entry:
    // - When the mirror does not track the job, the mirror adds the entry.
    //   When the mirror holds the job at a lower version, the persisted
    //   record replaces the held record.
    // - A non-terminal entry becomes unconfirmed, with the reason
    //   restarted. A terminal entry that the mirror adds is confirmed,
    //   because a terminal status does not change.
    // The mirror does not add the jobs in loaded_state::unreadable. A get()
    // of such a job reads the authoritative job store one time. Throws when
    // the persistence throws. Then the mirror does not change.
    cppcoro::task<loaded_state>
    load();

 private:
    // The constructor of the form that owns its persistence. owned_durable
    // must not be null.
    local_status_mirror(
        std::unique_ptr<mutable_store_intf> owned_durable,
        std::string name,
        authoritative_job_store_intf& jobs,
        std::chrono::seconds staleness_window,
        clock_intf& clock);

    // Returns the id in key when key has the form "jobs/JOB_ID". Otherwise,
    // returns std::nullopt.
    static std::optional<job_id>
    job_id_from_key(std::string const& key);

    // The body of track() and rejoin(). When clear_detached is true, the
    // entry is not detached after this call.
    cppcoro::task<void>
    track_entry(
        versioned_job_record seed,
        confirmation_state confirmation,
        bool clear_detached);

    // Returns the plain record that get() gives for entry, or throws by the
    // rules of get(). The caller must hold mutex_.
    job_record
    plain_record_locked(mirror_entry const& entry) const;

    // Returns true when entry is not terminal and unconfirmed for the
    // staleness window or longer. The caller must hold mutex_.
    bool
    is_stale_locked(mirror_entry const& entry) const;

    // Converts entry to the status view of one job. The caller must hold
    // mutex_.
    pool_job_status
    make_status_locked(mirror_entry const& entry) const;

    std::string const name_;

    // The memory store and the persistence of the form that owns its
    // persistence. Both are null for the other form.
    std::unique_ptr<mutable_store_intf> owned_durable_;
    std::unique_ptr<tracked_job_store> owned_persistence_;

    tracked_job_store& persistence_;
    authoritative_job_store_intf& jobs_;
    std::chrono::seconds const staleness_window_;
    clock_intf& clock_;

    // Makes track(), rejoin(), detach(), apply(), forget(), and load() run
    // one at a time. Thus,
    // the persisted values change in the same order as the entries. A
    // member that holds this lock does not hold mutex_ while it waits for
    // the persistence.
    cppcoro::async_mutex write_mutex_;

    // Locks entries_, ids_by_key_, and untracked_.
    mutable std::mutex mutex_;

    // The tracked jobs, by job id.
    std::map<job_id, mirror_entry> entries_;

    // The id of the tracked job for each request key.
    std::map<request_key, job_id> ids_by_key_;

    // The ids that untrack() removed.
    std::set<job_id> untracked_;
};

} // namespace cradle

#endif
