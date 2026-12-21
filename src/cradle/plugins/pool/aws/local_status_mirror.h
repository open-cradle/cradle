#ifndef CRADLE_PLUGINS_POOL_AWS_LOCAL_STATUS_MIRROR_H
#define CRADLE_PLUGINS_POOL_AWS_LOCAL_STATUS_MIRROR_H

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/inner/storage/mutable_store_intf.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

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
    // The mirror does not track the job.
    not_tracked = 3
};

// The local status view of the AWS pool. The pool gives the mirror from
// mutable_store(), thus the orchestrator reads job status from local state
// only. The mirror holds one entry for each tracked job. It holds no
// credentials and no result content.
//
// This form of the mirror has a subset of the full design. It holds the
// records that the pool seeds through track(), and the records that a
// writer gives to apply(). It does not read the authoritative store on a
// miss, and it does not mark entries as stale.
//
// All members are safe to call from more than one thread.
class local_status_mirror : public mutable_store_intf,
                            public pool_job_status_view_intf
{
 public:
    explicit local_status_mirror(std::string name);

    // Returns the name of this mirror instance.
    std::string const&
    name() const override;

    // The orchestrator does not write to the mirror. This member always
    // throws std::logic_error. The mirror changes only through track(),
    // apply(), and untrack().
    cppcoro::task<void>
    put(std::string key, mutable_value value) override;

    // For a key "jobs/JOB_ID" of a tracked job, returns the plain record of
    // the job, encoded with serialize_job_record. For an untracked job, and
    // for each other key, returns std::nullopt.
    cppcoro::task<std::optional<mutable_value>>
    get(std::string key) override;

    // Returns true only for a key "jobs/JOB_ID" of a tracked job.
    cppcoro::task<bool>
    exists(std::string key) override;

    // Returns the status of the tracked job for this request key, or
    // std::nullopt when the mirror tracks no job for the key. Reads only
    // local state.
    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override;

    // Starts to track the job of seed, with the given confirmation state.
    // When the mirror already tracks the job at the same or a higher
    // version, the held record stays, and only the confirmation state
    // changes.
    cppcoro::task<void>
    track(versioned_job_record seed, confirmation_state confirmation);

    // Applies a record that a writer of the authoritative store wrote. This
    // is the entry point through which the job store pushes each write into
    // the mirror. The mirror applies next only when it tracks the job, the
    // held status is not terminal, and next has a higher version than the
    // held record. An applied record makes the entry confirmed.
    cppcoro::task<apply_outcome>
    apply(versioned_job_record next);

    // Stops to track the job and removes its entry. Does nothing when the
    // mirror does not track the job. The pool uses this member to clean up
    // after a dispatch failure.
    void
    untrack(job_id const& id);

 private:
    // Returns the id in key when key has the form "jobs/JOB_ID". Otherwise,
    // returns std::nullopt.
    static std::optional<job_id>
    job_id_from_key(std::string const& key);

    std::string const name_;

    // Locks entries_ and ids_by_key_.
    mutable std::mutex mutex_;

    // The tracked jobs, by job id.
    std::map<job_id, mirror_entry> entries_;

    // The id of the tracked job for each request key.
    std::map<request_key, job_id> ids_by_key_;
};

} // namespace cradle

#endif
