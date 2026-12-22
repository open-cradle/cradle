#include <cradle/plugins/pool/aws/aws_pool.h>

#include <exception>
#include <memory>
#include <string>
#include <utility>

#include <boost/lexical_cast.hpp>
#include <boost/uuid/uuid.hpp>
#include <boost/uuid/uuid_generators.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <fmt/format.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/requests/generic.h>
#include <cradle/inner/utilities/logging.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/client_identity.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

namespace {

// Makes a random UUID string that identifies a new run. The id is unique
// with no coordination, and has the same form on all pools and hosts.
job_id
make_random_job_id()
{
    boost::uuids::random_generator gen;
    return boost::lexical_cast<std::string>(gen());
}

// Makes the first record of a new run: queued, version 1, attempt 1, and no
// wait reason.
versioned_job_record
make_initial_record(
    job_id const& id, request_key const& key, std::string const& pool_name)
{
    versioned_job_record initial;
    initial.record.id = id;
    initial.record.key = key;
    initial.record.pool_name = pool_name;
    initial.record.status = job_status::queued;
    initial.version = 1;
    initial.attempt = 1;
    return initial;
}

} // namespace

aws_pool::aws_pool(
    std::string name,
    cas_intf& cas,
    ac_intf& ac,
    local_status_mirror& mirror,
    authoritative_job_store_intf& jobs,
    job_dispatch_intf& dispatch,
    client_identity_provider_intf const& identity,
    aws_pool_settings settings)
    : name_{std::move(name)},
      cas_{cas},
      ac_{ac},
      mirror_{mirror},
      jobs_{jobs},
      dispatch_{dispatch},
      identity_{identity},
      settings_{std::move(settings)}
{
}

std::string const&
aws_pool::name() const
{
    return name_;
}

cas_intf&
aws_pool::cas()
{
    return cas_;
}

ac_intf&
aws_pool::ac()
{
    return ac_;
}

mutable_store_intf&
aws_pool::mutable_store()
{
    return mirror_;
}

cppcoro::task<job_id>
aws_pool::submit(job_spec spec)
{
    job_id const id{make_random_job_id()};
    std::string const client{identity_.client_id()};
    auto initial{make_initial_record(id, spec.key, name_)};

    auto const created{co_await jobs_.create_run(spec.key, initial, client)};
    if (created.outcome != create_run_outcome::created)
    {
        // This form of the pool does not attach to a run that exists.
        throw async_error{fmt::format(
            "pool {}: a run for this request exists (job {}), and this pool "
            "cannot attach to it",
            name_,
            created.id)};
    }

    // A coroutine cannot co_await in a handler. Thus, the handlers keep the
    // error, and the clean-up occurs after them.

    // The mirror persists the tracking entry before track() returns. Thus,
    // the entry is persisted before submit returns.
    std::exception_ptr track_error;
    try
    {
        co_await mirror_.track(
            std::move(initial), confirmation_state::confirmed);
    }
    catch (...)
    {
        track_error = std::current_exception();
    }
    if (track_error)
    {
        co_await clean_up_failed_submit(id, client);
        std::rethrow_exception(track_error);
    }

    std::exception_ptr dispatch_error;
    try
    {
        co_await dispatch_.dispatch(id, std::move(spec));
    }
    catch (aws_credentials_expired_error const&)
    {
        dispatch_error = std::current_exception();
    }
    catch (aws_transport_error const&)
    {
        dispatch_error = std::current_exception();
    }
    catch (std::exception const& e)
    {
        dispatch_error
            = std::make_exception_ptr(aws_transport_error{fmt::format(
                "pool {}: dispatch of job {} failed: {}",
                name_,
                id,
                e.what())});
    }
    catch (...)
    {
        dispatch_error = std::make_exception_ptr(aws_transport_error{
            fmt::format("pool {}: dispatch of job {} failed", name_, id)});
    }
    if (!dispatch_error)
    {
        co_return id;
    }

    co_await clean_up_failed_submit(id, client);
    std::rethrow_exception(dispatch_error);
}

cppcoro::task<void>
aws_pool::clean_up_failed_submit(job_id id, std::string client)
{
    // Best-effort clean-up: this client must not stay tracked for a job
    // that did not go to the dispatch queue.
    bool unregistered{true};
    try
    {
        co_await jobs_.unregister_tracker(id, client);
    }
    catch (...)
    {
        unregistered = false;
    }
    if (!unregistered)
    {
        ensure_logger("aws_pool")
            ->warn(
                "pool {}: could not remove the tracker entry of job {} after "
                "a failure in submit",
                name_,
                id);
    }
    bool forgotten{true};
    try
    {
        co_await mirror_.forget(id);
    }
    catch (...)
    {
        forgotten = false;
    }
    if (!forgotten)
    {
        ensure_logger("aws_pool")
            ->warn(
                "pool {}: could not remove job {} from the persisted list "
                "after a failure in submit",
                name_,
                id);
    }
}

cppcoro::task<void>
aws_pool::cancel(job_id)
{
    // This form of the pool does not detach the client. The cancel is
    // best-effort, thus a call that does nothing obeys the contract.
    co_return;
}

std::optional<pool_job_status>
aws_pool::find_job_status(request_key const& key) const
{
    return mirror_.find_job_status(key);
}

aws_pool_settings const&
aws_pool::settings() const
{
    return settings_;
}

std::unique_ptr<pool_intf>
make_aws_pool(
    std::string name,
    cas_intf& cas,
    ac_intf& ac,
    local_status_mirror& mirror,
    authoritative_job_store_intf& jobs,
    job_dispatch_intf& dispatch,
    client_identity_provider_intf const& identity,
    aws_pool_settings settings)
{
    return std::make_unique<aws_pool>(
        std::move(name),
        cas,
        ac,
        mirror,
        jobs,
        dispatch,
        identity,
        std::move(settings));
}

} // namespace cradle
