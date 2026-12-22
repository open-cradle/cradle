#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_POOL_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_POOL_H

#include <chrono>
#include <cstddef>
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
class job_dispatch_intf;
class local_status_mirror;
class mutable_store_intf;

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

    // Makes a new run for spec, and returns its id. The steps are:
    // 1. Make a new random-UUID id and a queued record at version 1 and
    //    attempt 1.
    // 2. Make the run in the authoritative job store for this client.
    // 3. Seed the mirror with the record, as confirmed. The mirror
    //    persists the tracking entry in this step.
    // 4. Give the job to the dispatch.
    // When step 3 throws, removes the tracker entry of this client, as a
    // best-effort action. Then throws the error of step 3.
    // When the dispatch throws, removes the tracker entry of this client,
    // the mirror entry, and the persisted entry, as a best-effort action.
    // Then throws the dispatch error when it is an aws_transport_error or
    // an aws_credentials_expired_error. Otherwise, throws an
    // aws_transport_error. Throws when the job store throws, or when a run
    // for spec.key exists already (this form does not attach to a run).
    // An aws_credentials_expired_error of the job store or of the dispatch
    // goes to the caller with no change.
    cppcoro::task<job_id>
    submit(job_spec spec) override;

    // This form does nothing. The cancel is best-effort. It makes no remote
    // call, thus it cannot fail with aws_credentials_expired_error. A later
    // form that calls the job store gives that error to the caller.
    cppcoro::task<void>
    cancel(job_id id) override;

    // Gives the status from the mirror. Reads no AWS state.
    std::optional<pool_job_status>
    find_job_status(request_key const& key) const override;

    // Returns the settings of this pool.
    aws_pool_settings const&
    settings() const;

 private:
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
