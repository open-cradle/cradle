#ifndef CRADLE_PLUGINS_POOL_AWS_VERSIONED_JOB_RECORD_H
#define CRADLE_PLUGINS_POOL_AWS_VERSIONED_JOB_RECORD_H

#include <cstdint>
#include <optional>
#include <string>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/storage/digest.h>

namespace cradle {

// The machine-readable kind of a failed status. The error text of the record
// also gives the reason.
enum class job_failure_kind : std::uint8_t
{
    provider_error = 0,
    attempt_bound_reached = 1,
    other = 2
};

// The job record of the AWS boundary: a plain job_record, and the fields for
// the status order, the attempt, and the wait reason. The status set does not
// change.
struct versioned_job_record
{
    job_record record;

    // The position in the status order of the job. It starts at 1 with the
    // first queued write. Each status write increases it, also a requeue.
    std::uint64_t version{1};

    // The execution attempt. It starts at 1 at submit. Only a requeue
    // increases it.
    std::uint32_t attempt{1};

    // An optional wait reason, for information only. It has a meaning only
    // when the status is queued. Only a requeue writes it, with the value
    // "retry". A receiver must not depend on it.
    std::optional<std::string> wait_reason;

    // The kind of failure. Only a failed status has a value.
    std::optional<job_failure_kind> failure_kind;
};

// Returns true when next can replace held in a status view. This is true
// only when both conditions are true:
// - The status of held is not terminal. A terminal status never changes,
//   also for a record with a higher attempt.
// - The version of next is higher than the version of held.
// The function does not examine the attempt or the status transition. A
// requeue (queued, with the next attempt and a higher version) is thus
// later. A resynchronization can skip versions, thus a gap in the versions
// is permitted.
bool
is_later_status(
    versioned_job_record const& held, versioned_job_record const& next);

// Encodes a versioned job record as opaque bytes. The current mechanism is
// msgpack.
mutable_value
serialize_versioned_job_record(versioned_job_record const& value);

// Decodes a versioned job record from opaque bytes. The decoder ignores
// unknown fields after the known fields, thus a later encoding can add
// fields. Throws on malformed bytes, and on a status or failure kind that is
// out of range.
versioned_job_record
deserialize_versioned_job_record(mutable_value const& bytes);

} // namespace cradle

#endif
