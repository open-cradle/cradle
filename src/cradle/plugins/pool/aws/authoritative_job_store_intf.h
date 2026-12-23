#ifndef CRADLE_PLUGINS_POOL_AWS_AUTHORITATIVE_JOB_STORE_INTF_H
#define CRADLE_PLUGINS_POOL_AWS_AUTHORITATIVE_JOB_STORE_INTF_H

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/plugins/pool/aws/aws_key_conventions.h>
#include <cradle/plugins/pool/aws/remote_storage.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

// The settings of the AWS job store adapter. The remote adapters define this
// type.
struct aws_job_store_settings;

// The outcome of create_run.
enum class create_run_outcome : std::uint8_t
{
    // The call wrote the entry, the record, and the tracker entry.
    created = 0,
    // An entry for the request key exists.
    exists = 1
};

// The result of create_run.
struct create_run_result
{
    create_run_outcome outcome{create_run_outcome::created};
    // The new id, or the id of the entry that exists.
    job_id id;
    // The entry as the store holds it.
    inflight_entry entry;
};

// The outcome of detach_tracker.
enum class detach_outcome : std::uint8_t
{
    // This client has no tracker entry.
    not_tracked = 0,
    // Other tracker entries remain. The store gives this outcome for each
    // record status, also when the record is terminal. The store also
    // gives this outcome when cancel_if_last is false and this was the
    // last tracker entry of a run that is not terminal. Then the run
    // continues with no tracker.
    others_remain = 1,
    // This was the last tracker entry, and the record was not terminal. The
    // same transaction wrote cancelled at the next version.
    last_run_cancelled = 2,
    // This was the last tracker entry, and the record was terminal. The
    // status did not change.
    last_run_terminal = 3
};

// One item of a snapshot read. record is empty when the record is absent.
struct snapshot_item
{
    job_id id;
    std::optional<versioned_job_record> record;
};

// The port to the authoritative job store. It supplies the conditional
// writes, the one-off reads, the snapshot reads, and the tracker operations
// that the mutable-store contract does not supply. This port is internal to
// the AWS pool library. The orchestrator does not see it. Each method throws
// aws_transport_error on a transport fault or a service fault, and
// aws_credentials_expired_error on expired credentials.
class authoritative_job_store_intf
{
 public:
    virtual ~authoritative_job_store_intf() = default;

    // Returns the name of this store instance.
    virtual std::string const&
    name() const
        = 0;

    // Makes the in-flight entry of key only if it is absent. When the call
    // makes the entry, it also writes the record of the job (initial, at
    // version 1) and the tracker entry of client. When concurrent first
    // calls occur, exactly one call gives created.
    virtual cppcoro::task<create_run_result>
    create_run(
        request_key key, versioned_job_record initial, std::string client)
        = 0;

    // Replaces an entry that still names stale_id with a new run, as
    // create_run does. Returns false when a different writer changed the
    // entry first.
    virtual cppcoro::task<bool>
    replace_stale_run(
        request_key key,
        job_id stale_id,
        versioned_job_record initial,
        std::string client)
        = 0;

    // Adds the tracker entry of client to the job.
    virtual cppcoro::task<void>
    register_tracker(job_id id, std::string client) = 0;

    // Removes the tracker entry of client from the job.
    virtual cppcoro::task<void>
    unregister_tracker(job_id id, std::string client) = 0;

    // Removes the tracker entry of client. When cancel_if_last is true, no
    // tracker entry remains, and the record is not terminal, the same
    // conditional step writes cancelled at the next version. The pool
    // always sets cancel_if_last. When it is false, see others_remain.
    virtual cppcoro::task<detach_outcome>
    detach_tracker(job_id id, std::string client, bool cancel_if_last) = 0;

    // Reads one record. Returns std::nullopt when the record is absent.
    virtual cppcoro::task<std::optional<versioned_job_record>>
    get_record(job_id id) = 0;

    // Reads a batch of records, for snapshots and for the reconciliation
    // sweep.
    virtual cppcoro::task<std::vector<snapshot_item>>
    get_records(std::vector<job_id> ids) = 0;
};

// Makes the client-side AWS job store. Throws config_error when
// config.resource_id is empty. A build without the remote adapters throws
// config_error.
std::unique_ptr<authoritative_job_store_intf>
make_aws_job_store(
    remote_storage_config config, aws_job_store_settings settings);

} // namespace cradle

#endif
