#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_POOL_ERRORS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_POOL_ERRORS_H

#include <cradle/inner/requests/generic.h>

namespace cradle {

// These error classes derive from async_error. A caller that does not link
// the AWS pool library catches them as async_error. A caller that links the
// library can tell them apart.

// A transport fault or a service fault of a remote call.
class aws_transport_error : public async_error
{
 public:
    using async_error::async_error;
};

// The client credentials are expired or not valid. An example is the end of
// a workstation session. This error is different from a transient fault.
class aws_credentials_expired_error : public async_error
{
 public:
    using async_error::async_error;
};

// A non-terminal entry stayed unconfirmed for the full staleness window.
class aws_status_stale_error : public async_error
{
 public:
    using async_error::async_error;
};

// The authoritative record expired, and the action cache has no result.
class job_record_lost_error : public async_error
{
 public:
    using async_error::async_error;
};

// The status channel is absent, or the AWS side made it again.
class status_channel_lost_error : public async_error
{
 public:
    using async_error::async_error;
};

} // namespace cradle

#endif
