#ifndef CRADLE_INNER_RESOLVE_RESOLVE_POOL_H
#define CRADLE_INNER_RESOLVE_RESOLVE_POOL_H

#include <cstddef>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/poll_cadence.h>
#include <cradle/inner/storage/digest.h>

namespace cradle {

class ac_intf;
class cas_intf;
class local_context_intf;
class mutable_store_intf;
class pool_intf;
struct job_record;

// Observes the per-job record of a job on the mutable store of the pool until
// the record has a terminal status. The poll uses a bounded backoff. The
// cadence argument gives the bounds of the backoff. Returns the terminal
// record. Throws on a genuine backend fault. The context supplies the
// cancellable coroutine delay between two polls, thus the poll does not block
// a pool thread.
cppcoro::task<job_record>
observe_until_terminal(
    local_context_intf& ctx, pool_intf& pool, job_id id, poll_cadence cadence);

// Observes the per-job record of a job as the overload above does. This
// overload reads the cadence from the service config of the context
// resources (read_poll_cadence). When the cadence keys are absent, the
// default bounds apply. Throws config_error on an invalid cadence value.
cppcoro::task<job_record>
observe_until_terminal(local_context_intf& ctx, pool_intf& pool, job_id id);

// Serializes the caller's remote config (domain, Thinknode session, ...) into
// the job context field when ctx implements remote_context_intf; otherwise
// returns an empty context id (provider-agnostic worker path).
context_id
make_pool_job_context(local_context_intf& ctx);

// The job-path branch for one leaf. The poll cadence comes from the service
// config of the context resources (read_poll_cadence), and the function
// reads it one time. When the pool's AC already associates the
// request key with a digest, returns the content by that digest without
// submitting a job (the AC-hit short-circuit). Otherwise builds the job spec
// (classifying inputs into the pool's CAS), submits it, observes to terminal,
// and on success returns the result content by its digest; on a failed or
// cancelled terminal state, throws surfacing the recorded error or
// cancellation. Returns the serialized result content as a blob, which the
// caller deserializes into the leaf's value type.
cppcoro::task<blob>
resolve_leaf_on_pool(
    local_context_intf& ctx,
    pool_intf& pool,
    provider_id provider,
    request_key key,
    context_id context,
    std::vector<blob> serialized_inputs,
    std::size_t input_size_boundary);

} // namespace cradle

#endif
