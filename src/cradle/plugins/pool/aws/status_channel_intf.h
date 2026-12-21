#ifndef CRADLE_PLUGINS_POOL_AWS_STATUS_CHANNEL_INTF_H
#define CRADLE_PLUGINS_POOL_AWS_STATUS_CHANNEL_INTF_H

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/plugins/pool/aws/remote_storage.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

// One status change that the client received from its status channel.
struct status_change_message
{
    // The record that a writer of the authoritative job store wrote.
    versioned_job_record change;

    // The token that acknowledge() needs to remove the message from the
    // channel. The token holds no secret. It has no meaning to the client.
    std::string receipt;
};

// The view of the client on its own status channel. The AWS side sends each
// status change of a job that the client tracks to this channel. This port
// is internal to the AWS pool library. It has no AWS SDK dependency, thus a
// test can supply a fake.
//
// All members are safe to call from more than one thread.
class status_channel_intf
{
 public:
    virtual ~status_channel_intf() = default;

    // Returns the name of the channel. The name comes from the client id
    // (see make_status_channel_name).
    virtual std::string const&
    channel_name() const
        = 0;

    // Waits for messages for max_wait or less. Returns the messages that
    // arrive, or an empty vector at the end of the wait. The channel does
    // not guarantee the order of the messages. A message can arrive more
    // than one time. A message that the client does not acknowledge can
    // arrive again.
    // Throws std::invalid_argument when max_wait is more than 20 seconds.
    // Throws aws_transport_error on a transport fault,
    // aws_credentials_expired_error on expired credentials, and
    // status_channel_lost_error when the channel is absent or the AWS side
    // made it again.
    virtual cppcoro::task<std::vector<status_change_message>>
    receive(std::chrono::seconds max_wait) = 0;

    // Removes the messages with the given receipts from the channel. The
    // client calls this member only after it applied the messages.
    virtual cppcoro::task<void>
    acknowledge(std::vector<std::string> receipts) = 0;

    // Returns the identity of the current incarnation of the channel. When
    // the value is different from an earlier value, the AWS side made the
    // channel again, and the messages that the channel held are possibly
    // lost.
    virtual cppcoro::task<std::string>
    generation() = 0;

    // Ends a receive that waits, for example at shutdown. The receive then
    // returns at the end of its wait or earlier. It is safe to call this
    // member from any thread.
    virtual void
    interrupt()
        = 0;
};

// Makes the client-side AWS status channel with the name channel_name. The
// channel does not make the queue: the AWS side must supply it. A build
// without the remote adapters throws config_error.
std::unique_ptr<status_channel_intf>
make_aws_status_channel(
    remote_storage_config config, std::string channel_name);

} // namespace cradle

#endif
