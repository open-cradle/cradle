#include <cradle/external_job_status.h>

#include <optional>
#include <string>

#include <cradle/external/external_api_impl.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/service/resources.h>

namespace cradle {

namespace external {

namespace {

api_job_state
to_api_job_state(job_status status)
{
    switch (status)
    {
        case job_status::running:
            return api_job_state::running;
        case job_status::succeeded:
            return api_job_state::succeeded;
        case job_status::failed:
            return api_job_state::failed;
        case job_status::cancelled:
            return api_job_state::cancelled;
        case job_status::queued:
        default:
            return api_job_state::queued;
    }
}

api_status_confidence
to_api_status_confidence(status_confidence confidence)
{
    switch (confidence)
    {
        case status_confidence::possibly_stale:
            return api_status_confidence::possibly_stale;
        case status_confidence::unknown:
            return api_status_confidence::unknown;
        case status_confidence::confirmed:
        default:
            return api_status_confidence::confirmed;
    }
}

api_staleness_reason
to_api_staleness_reason(staleness_reason reason)
{
    switch (reason)
    {
        case staleness_reason::disconnected:
            return api_staleness_reason::disconnected;
        case staleness_reason::resynchronizing:
            return api_staleness_reason::resynchronizing;
        case staleness_reason::restarted:
            return api_staleness_reason::restarted;
        case staleness_reason::credentials_expired:
            return api_staleness_reason::credentials_expired;
        case staleness_reason::none:
        default:
            return api_staleness_reason::none;
    }
}

api_job_status
to_api_job_status(pool_job_status const& status)
{
    api_job_status result;
    result.job_id = status.id;
    result.state = to_api_job_state(status.status);
    result.attempt = status.attempt;
    result.wait_reason = status.wait_reason;
    result.confidence = to_api_status_confidence(status.confidence);
    result.staleness_reason = to_api_staleness_reason(status.reason);
    result.error = status.error;
    return result;
}

} // namespace

std::optional<api_job_status>
get_pool_job_status(
    api_service& service,
    std::string const& pool_name,
    std::string const& request_key)
{
    // inner_resources::pool throws when the service has no such pool.
    pool_intf& pool{service.impl().get_service_core().pool(pool_name)};
    auto const* view{dynamic_cast<pool_job_status_view_intf const*>(&pool)};
    if (view == nullptr)
    {
        return std::nullopt;
    }
    auto const opt_status{view->find_job_status(request_key)};
    if (!opt_status)
    {
        return std::nullopt;
    }
    return to_api_job_status(*opt_status);
}

} // namespace external

} // namespace cradle
