#ifndef CRADLE_INNER_POOL_POOL_JOB_STATUS_VIEW_H
#define CRADLE_INNER_POOL_POOL_JOB_STATUS_VIEW_H

#include <cstdint>
#include <optional>
#include <string>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>

namespace cradle {

// How well the holder of a job status can confirm that the status is current.
enum class status_confidence : std::uint8_t
{
    // The entry is confirmed as current.
    confirmed = 0,
    // The entry is not confirmed, and it is in the staleness window.
    possibly_stale = 1,
    // The entry is not confirmed, and it is after the staleness window.
    unknown = 2
};

// Why a status is not confirmed. The value is none when the confidence is
// confirmed.
enum class staleness_reason : std::uint8_t
{
    none = 0,
    disconnected = 1,
    resynchronizing = 2,
    restarted = 3,
    credentials_expired = 4
};

// The status of one job, as a set of separate values.
struct pool_job_status
{
    job_id id;
    request_key key;
    job_status status{job_status::queued};
    std::uint32_t attempt{1};
    std::optional<std::string> wait_reason;
    status_confidence confidence{status_confidence::confirmed};
    staleness_reason reason{staleness_reason::none};
    // The error text. Only a failed status has a value.
    std::string error;
};

// An optional read-only view that a pool can realize in addition to
// pool_intf. This view is not part of pool_intf. It adds no wait, no push,
// and no callback. This header has no compiled code.
class pool_job_status_view_intf
{
 public:
    virtual ~pool_job_status_view_intf() = default;

    // Returns the status of the job that serves this request key on this
    // client. Returns std::nullopt when this client tracks no such job. The
    // call reads only local state.
    virtual std::optional<pool_job_status>
    find_job_status(request_key const& key) const = 0;
};

} // namespace cradle

#endif
