#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <exception>
#include <memory>
#include <optional>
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
#include <cradle/plugins/pool/aws/aws_key_conventions.h>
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

    // Each pass does step 2. A pass goes on to the next pass only when a
    // different writer replaced a stale run first.
    for (int pass{0}; pass <= max_stale_replace_retries; ++pass)
    {
        auto created{co_await jobs_.create_run(spec.key, initial, client)};
        if (created.outcome == create_run_outcome::created)
        {
            co_return co_await start_new_run(
                std::move(initial), std::move(spec), client);
        }
        job_id const existing_id{created.id};
        auto const outcome{
            co_await attach_or_replace(std::move(created), initial, client)};
        if (outcome == attach_outcome::attached)
        {
            co_return existing_id;
        }
        if (outcome == attach_outcome::replaced)
        {
            co_return co_await start_new_run(
                std::move(initial), std::move(spec), client);
        }
    }
    throw aws_transport_error{fmt::format(
        "pool {}: could not replace a stale run for request {} after {} "
        "retries",
        name_,
        spec.key,
        max_stale_replace_retries)};
}

cppcoro::task<job_id>
aws_pool::start_new_run(
    versioned_job_record initial, job_spec spec, std::string client)
{
    job_id const id{initial.record.id};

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

cppcoro::task<aws_pool::attach_outcome>
aws_pool::attach_or_replace(
    create_run_result existing,
    versioned_job_record initial,
    std::string client)
{
    job_id const existing_id{existing.id};
    // When the mirror tracked the run before this call, a failure must not
    // remove the tracking of the earlier submit.
    bool const tracked_before{mirror_.find_entry(existing_id).has_value()};

    // Step 5: register before the read. Thus, when a last detach races
    // with this attach, the detach fails, or the read gives cancelled.
    std::optional<versioned_job_record> record;
    std::exception_ptr read_error;
    try
    {
        co_await jobs_.register_tracker(existing_id, client);
        record = co_await jobs_.get_record(existing_id);
    }
    catch (...)
    {
        read_error = std::current_exception();
    }
    if (read_error)
    {
        if (!tracked_before)
        {
            co_await remove_tracker_best_effort(
                existing_id, client, "after a failed attach");
        }
        std::rethrow_exception(read_error);
    }

    auto const verdict{classify_inflight_entry(
        existing.entry,
        record,
        wall_now(),
        settings_.record_grace_period,
        settings_.inflight_stale_after)};
    if (verdict == inflight_verdict::live)
    {
        co_await attach_to_live_run(
            existing_id, std::move(record), initial, client, tracked_before);
        co_return attach_outcome::attached;
    }

    // Step 7: the run is stale. This client must not stay a tracker of it.
    co_await remove_tracker_best_effort(existing_id, client, "of a stale run");
    auto const key{initial.record.key};
    bool const replaced{co_await jobs_.replace_stale_run(
        key, existing_id, std::move(initial), std::move(client))};
    co_return replaced ? attach_outcome::replaced : attach_outcome::retry;
}

cppcoro::task<void>
aws_pool::attach_to_live_run(
    job_id existing_id,
    std::optional<versioned_job_record> record,
    versioned_job_record const& initial,
    std::string client,
    bool tracked_before)
{
    // Step 6. A present record comes from a strongly consistent read after
    // the registration, thus the seed is confirmed. When the record is
    // absent, the seed has version 0, thus the first record applies. The
    // seed is unconfirmed, thus the sync component reads the record later.
    auto confirmation{confirmation_state::confirmed};
    versioned_job_record seed;
    if (record)
    {
        seed = std::move(*record);
    }
    else
    {
        seed = make_initial_record(existing_id, initial.record.key, name_);
        seed.version = 0;
        confirmation = confirmation_state::unconfirmed;
    }

    std::exception_ptr track_error;
    try
    {
        co_await mirror_.track(std::move(seed), confirmation);
    }
    catch (...)
    {
        track_error = std::current_exception();
    }
    if (track_error)
    {
        if (!tracked_before)
        {
            co_await clean_up_failed_submit(existing_id, std::move(client));
        }
        std::rethrow_exception(track_error);
    }
}

std::chrono::system_clock::time_point
aws_pool::wall_now() const
{
    return settings_.wall_clock ? settings_.wall_clock()
                                : std::chrono::system_clock::now();
}

cppcoro::task<void>
aws_pool::remove_tracker_best_effort(
    job_id id, std::string client, char const* context)
{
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
                "pool {}: could not remove the tracker entry of job {} {}",
                name_,
                id,
                context);
    }
}

cppcoro::task<void>
aws_pool::clean_up_failed_submit(job_id id, std::string client)
{
    // Best-effort clean-up: this client must not stay tracked for a job
    // that did not go to the dispatch queue, or for a failed attach.
    co_await remove_tracker_best_effort(
        id, std::move(client), "after a failure in submit");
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
