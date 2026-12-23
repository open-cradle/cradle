#ifndef INCLUDE_CRADLE_EXTERNAL_JOB_STATUS_H
#define INCLUDE_CRADLE_EXTERNAL_JOB_STATUS_H

#include <cstdint>
#include <optional>
#include <string>

namespace cradle {

namespace external {

class api_service;

// The state of a job, as the C++ API shows it.
enum class api_job_state : std::uint8_t
{
    queued,
    running,
    succeeded,
    failed,
    cancelled
};

// How well the client can confirm that a job status is current.
enum class api_status_confidence : std::uint8_t
{
    confirmed,
    possibly_stale,
    unknown
};

// Why a job status is not confirmed. The value is none when the confidence
// is confirmed.
enum class api_staleness_reason : std::uint8_t
{
    none,
    disconnected,
    resynchronizing,
    restarted,
    credentials_expired
};

// The job status of one request, as separate values for a front end.
struct api_job_status
{
    std::string job_id;
    api_job_state state{api_job_state::queued};
    std::uint32_t attempt{1};
    std::optional<std::string> wait_reason;
    // The staleness indication.
    api_status_confidence confidence{api_status_confidence::confirmed};
    api_staleness_reason staleness_reason{api_staleness_reason::none};
    // The error text. Only the failed state has a value.
    std::string error;
};

// Returns the status of the job that serves request_key on the named pool,
// as this client sees it. Returns std::nullopt when the pool tracks no such
// job, or when the pool does not supply a job status view. Throws when the
// service has no pool with the name pool_name. The function reads only local
// state, and does not call a remote service.
std::optional<api_job_status>
get_pool_job_status(
    api_service& service,
    std::string const& pool_name,
    std::string const& request_key);

} // namespace external

} // namespace cradle

#endif
