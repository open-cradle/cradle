#ifndef CRADLE_PLUGINS_POOL_AWS_JOB_DISPATCH_INTF_H
#define CRADLE_PLUGINS_POOL_AWS_JOB_DISPATCH_INTF_H

#include <string>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_types.h>

namespace cradle {

// The port through which an aws_pool gives a runnable job to the AWS side
// for execution. CRADLE defines this shape. The AWS side implements it, and
// owns the symmetric wire encoding onto the dispatch queue. An
// implementation carries only runnable work. It does not carry the request
// dependency graph.
class job_dispatch_intf
{
 public:
    virtual ~job_dispatch_intf() = default;

    // Returns the name of this dispatch instance, for the selection of a
    // named instance and for logs.
    virtual std::string const&
    name() const
        = 0;

    // Gives a runnable job to the AWS side. Before this call, the pool gives
    // the job an id and records it as queued. The implementation encodes the
    // job_spec and puts it on the queue. Returns when the queue accepts the
    // job for delivery. Acceptance means that the job will execute
    // eventually. Throws on a genuine transport fault. The pool then shows
    // the fault as a backend error.
    virtual cppcoro::task<void>
    dispatch(job_id id, job_spec spec) = 0;
};

} // namespace cradle

#endif
