#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_POOL_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_POOL_H

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>

namespace cradle {

class ac_intf;
class authoritative_job_store_intf;
class cas_intf;
class client_identity_provider_intf;
struct create_run_result;
class job_dispatch_intf;
class local_status_mirror;
class mutable_store_intf;
struct versioned_job_record;

// The settings of an AWS pool. The registration dispatcher makes them from
// the service config. The inner observe loop reads the poll cadence from
// the same config, thus these settings do not hold it.
struct aws_pool_settings
{
    // The serialized-size boundary for the input classification, in bytes.
    std::size_t input_size_boundary{1024};

    // The age after which a live in-flight entry with an absent record is
    // stale.
    std::chrono::seconds record_grace_period{60};

    // An optional age after which a non-terminal in-flight entry with no
    // version change is stale. When empty, this rule is off. When set, the
    // value must be more than the supported run length of 12 hours.
    std::optional<std::chrono::hours> inflight_stale_after;

    // The source of the wall-clock time for the stale-entry rule. The
    // in-flight entry holds a wall-clock creation time, thus the monotonic
    // clock_intf cannot supply this time. When empty, the pool uses
    // std::chrono::system_clock::now(). A test can supply a manual time.
    std::function<std::chrono::system_clock::time_point()> wall_clock;
};

// The realization of pool_intf whose storage and workers run in AWS. The
// orchestrator cannot see a difference from the local pool.
// mutable_store() gives the local status mirror, thus a poll reads only
// local state. This class has no AWS SDK dependency.
//
// The pool does not own its components. The caller must keep them valid
// for the life of the pool.
class aws_pool : public pool_intf, public pool_job_status_view_intf
{
 public:
    aws_pool(
        std::string name,
        cas_intf& cas,
        ac_intf& ac,
        local_status_mirror& mirror,
        authoritative_job_store_intf& jobs,
        job_dispatch_intf& dispatch,
        client_identity_provider_intf const& identity,
        aws_pool_settings settings);

    std::string const&
    name() const override;

    cas_intf&
    cas() override;

    ac_intf&
    ac() override;

    // Returns the local status mirror. A poll of the mirror reads no AWS
    // state.
    mutable_store_intf&
    mutable_store() override;

    // Gives the id of a run for spec. The run is new, or it is a live run
    // of a different submitter. The caller cannot see the difference. The
    // steps are:
    // 1. Make a new random-UUID id and a queued record at version 1 and
    //    attempt 1.
    // 2. Make the run in the authoritative job store for this client. When
    //    the store makes the run, go to step 3. When a run for spec.key
    //    exists, go to step 5.
    // 3. Seed the mirror with the record, as confirmed. The mirror
    //    persists the tracking entry in this step.
    // 4. Give the job to the dispatch. Return the new id.
    // 5. Add the tracker entry of this client to the existing run. Then
    //    read its record. Then apply the stale-entry rule
    //    (classify_inflight_entry).
    // 6. When the run is live, seed the mirror with the record, and return
    //    the existing id. When the record is absent, the seed is a queued
    //    record at version 0, as unconfirmed, thus the sync component
    //    reads the record later.
    // 7. When the run is stale, remove the tracker entry of this client, as
    //    a best-effort action. Then replace the run with the new run. When
    //    the replacement occurs, go to step 3. When a different writer
    //    changed the entry first, go to step 2 again, at most
    //    max_stale_replace_retries times.
    // When step 3 or step 6 throws, or the read of step 5 throws, removes
    // the tracker entry of this client and the mirror entry, as a
    // best-effort action. Then throws the error. This clean-up does not
    // occur when the mirror tracked the existing run before this call.
    // When this client detached from the existing run before this call (a
    // cancel), step 6 also clears the detached flag of the mirror entry.
    // Then a failure removes only the tracker entry of this client.
    // When the dispatch throws, removes the tracker entry of this client,
    // the mirror entry, and the persisted entry, as a best-effort action.
    // Then throws the dispatch error when it is an aws_transport_error or
    // an aws_credentials_expired_error. Otherwise, throws an
    // aws_transport_error. Throws when the job store throws. Throws an
    // aws_transport_error when all retries of step 7 fail. An
    // aws_credentials_expired_error of the job store or of the dispatch
    // goes to the caller with no change.
    cppcoro::task<job_id>
    submit(job_spec spec) override;

    // The number of times that submit goes to step 2 again after a
    // different writer replaced a stale run first. TENTATIVE.
    static constexpr int max_stale_replace_retries{3};

    // Detaches this client from the job. The run continues for the other
    // clients. The steps are:
    // 1. When the mirror does not track the job, or this client already
    //    detached from it, do nothing. Make no remote call.
    // 2. Remove the tracker entry of this client with detach_tracker, with
    //    cancel_if_last set. When this was the last tracker entry and the
    //    record was not terminal, the job store also writes cancelled in
    //    the same transaction. Thus, only the last cancel cancels the run.
    // 3. Mark the mirror entry as detached, and persist it. A held terminal
    //    status stays. Otherwise, this client then sees cancelled.
    // The cancel is best-effort: it does not stop work that is in
    // progress. Each error of the job store goes to the caller with no
    // change, also aws_credentials_expired_error. Then the mirror does not
    // change. When the persistence of step 3 throws, the memory entry is
    // detached, and this member throws the error.
    cppcoro::task<void>
    cancel(job_id id) override;

    // Gives the status from the mirror. Reads no AWS state.
    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override;

    // Returns the settings of this pool.
    aws_pool_settings const&
    settings() const;

 private:
    // The outcome of steps 5 to 7 of submit.
    enum class attach_outcome : std::uint8_t
    {
        // The client attached to the live run that exists.
        attached = 0,
        // The store replaced the stale run with the new run.
        replaced = 1,
        // A different writer changed the entry first. Go to step 2 again.
        retry = 2
    };

    // Does steps 3 and 4 of submit for the new run of initial, and returns
    // its id.
    cppcoro::task<job_id>
    start_new_run(
        versioned_job_record initial, job_spec spec, std::string client);

    // Does steps 5 to 7 of submit for the run that existing names.
    // initial is the record of the new run for a replacement.
    cppcoro::task<attach_outcome>
    attach_or_replace(
        create_run_result existing,
        versioned_job_record initial,
        std::string client);

    // How the mirror tracked an existing run before an attach to it.
    enum class prior_tracking : std::uint8_t
    {
        // The mirror did not track the run.
        none = 0,
        // The mirror tracked the run, and this client did not detach.
        active = 1,
        // The mirror tracked the run, and this client detached from it (a
        // cancel). The tracker entry of this client was removed.
        detached = 2
    };

    // Does step 6 of submit: seeds the mirror for the live run existing_id
    // from record. When record is std::nullopt, the seed is a queued
    // record at version 0, as unconfirmed. When prior is detached, the
    // entry is not detached after this call. On a failure, cleans up as
    // submit tells, and throws the error.
    cppcoro::task<void>
    attach_to_live_run(
        job_id existing_id,
        std::optional<versioned_job_record> record,
        versioned_job_record const& initial,
        std::string client,
        prior_tracking prior);

    // Returns the wall-clock time for the stale-entry rule.
    std::chrono::system_clock::time_point
    wall_now() const;

    // Removes the tracker entry of client for job id. This member is a
    // best-effort action: it logs a failure and does not throw.
    cppcoro::task<void>
    remove_tracker_best_effort(
        job_id id, std::string client, char const* context);

    // Removes the tracker entry of client for job id, and makes the mirror
    // forget the job. Each step is a best-effort action: this member logs a
    // failure and does not throw.
    cppcoro::task<void>
    clean_up_failed_submit(job_id id, std::string client);

    std::string const name_;
    cas_intf& cas_;
    ac_intf& ac_;
    local_status_mirror& mirror_;
    authoritative_job_store_intf& jobs_;
    job_dispatch_intf& dispatch_;
    client_identity_provider_intf const& identity_;
    aws_pool_settings settings_;
};

// Makes an aws_pool on the given components. The result is owned through
// the base interface, for registration on inner_resources. The pool does
// not own the components.
std::unique_ptr<pool_intf>
make_aws_pool(
    std::string name,
    cas_intf& cas,
    ac_intf& ac,
    local_status_mirror& mirror,
    authoritative_job_store_intf& jobs,
    job_dispatch_intf& dispatch,
    client_identity_provider_intf const& identity,
    aws_pool_settings settings);

} // namespace cradle

#endif
