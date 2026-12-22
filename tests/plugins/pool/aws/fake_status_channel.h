#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_STATUS_CHANNEL_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_STATUS_CHANNEL_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/plugins/pool/aws/status_channel_intf.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "test_clock.h"

namespace cradle {

// An in-memory fake of the status channel of one client, for tests only.
// It plays the queue of the AWS side:
// - send() puts a message in the queue, as the fan-out of the AWS side
//   does.
// - receive() gives all visible messages, and makes them invisible for the
//   visibility timeout. A message that the client does not acknowledge
//   becomes visible again after the visibility timeout, on the test clock.
// - acknowledge() removes the messages with the given receipts.
//
// receive() waits on the test clock. It returns early when a message
// arrives, when a fault starts, or when interrupt() is called. A call of
// interrupt() when no receive waits ends the next receive at once. Thus, a
// stop request cannot get lost between two receives.
//
// The fault controls change the next sends, or all later calls, until a
// test resets them. The wait controls let a test wait for the sync
// component with no fixed sleep. Each wait control has a real-time limit,
// so that a test that fails does not hang.
//
// All members are safe to call from more than one thread.
class fake_status_channel : public status_channel_intf
{
 public:
    // The default visibility timeout of a received message.
    static constexpr std::chrono::seconds default_visibility_timeout{30};

    // The real-time limit of a wait control.
    static constexpr std::chrono::milliseconds default_wait_limit{10000};

    // Makes an empty channel with the name name. The channel gets the time
    // from clock. The caller must keep clock valid for the life of the
    // channel.
    fake_status_channel(
        std::string name,
        test_clock& clock,
        std::chrono::seconds visibility_timeout = default_visibility_timeout);

    std::string const&
    channel_name() const override;

    // Throws std::invalid_argument when max_wait is negative or more than
    // 20 seconds.
    cppcoro::task<std::vector<status_change_message>>
    receive(std::chrono::seconds max_wait) override;

    // Removes the messages with the given receipts. Ignores a receipt that
    // the channel does not know. Throws the current fault, as receive()
    // does.
    cppcoro::task<void>
    acknowledge(std::vector<std::string> receipts) override;

    // Returns "NAME/generation-N", with the name of the channel. N changes
    // only through recreate(). Thus, two channels never give the same
    // generation, as for two queues on the AWS side.
    cppcoro::task<std::string>
    generation() override;

    void
    interrupt() override;

    // Test control: puts change in the queue, as the fan-out does. The
    // controls drop_next, duplicate_next, and reorder_window apply. When
    // the channel is absent (see remove()), the message is lost.
    void
    send(versioned_job_record change);

    // Test control: the next n sends are lost.
    void
    drop_next(std::size_t n);

    // Test control: each of the next n sends puts two copies in the queue.
    // Each copy has its own receipt.
    void
    duplicate_next(std::size_t n);

    // Test control: the channel holds the next n sends, then puts them in
    // the queue in the opposite order. Then the control is off. A value of
    // 0 or 1 turns this control off and puts the held messages in the
    // queue in their order.
    void
    reorder_window(std::size_t n);

    // Test control: each later receive() and acknowledge() throws
    // aws_transport_error, until reconnect(). A receive that waits throws
    // at once. The queue keeps its messages.
    void
    disconnect();

    // Test control: each later receive() and acknowledge() throws
    // aws_credentials_expired_error, until reconnect().
    void
    expire_credentials();

    // Test control: ends the fault of disconnect() or
    // expire_credentials().
    void
    reconnect();

    // Test control: the AWS side makes the channel again. The generation
    // changes, and the channel loses all its messages. This also ends the
    // effect of remove().
    void
    recreate();

    // Test control: the channel becomes absent. Each later receive(),
    // acknowledge(), and generation() throws status_channel_lost_error,
    // until recreate().
    void
    remove();

    // Test control: the number of receive() calls, also the calls that
    // threw. The count changes when the call starts.
    std::size_t
    receive_calls() const;

    // Test control: the number of messages that receive() gave.
    std::size_t
    delivered_count() const;

    // Test control: returns the change of each message that receive()
    // gave, in the order of delivery.
    std::vector<versioned_job_record>
    delivered_changes() const;

    // Test control: the number of receipts that acknowledge() removed.
    std::size_t
    acknowledged_count() const;

    // Test control: the number of messages that drop_next() or an absent
    // channel lost.
    std::size_t
    dropped_count() const;

    // Test control: the number of messages that the channel holds. This
    // count includes the queued messages, the messages of the reorder
    // window, and the received messages that the client did not
    // acknowledge.
    std::size_t
    pending() const;

    // Test control: blocks until receive_calls() is n or more. Returns
    // false when the real-time limit ends first.
    bool
    wait_for_receive_calls(
        std::size_t n,
        std::chrono::milliseconds limit = default_wait_limit) const;

    // Test control: blocks until pending() is 0 and a receive waits on the
    // test clock. Then the client applied each message that it received.
    // Returns the receive_calls() value at that time, or 0 when the
    // real-time limit ends first. When the test then moves the clock to
    // the end of the wait, the receive returns, and the next receive
    // starts after the sync component completed its cycle.
    std::size_t
    wait_for_idle_receive(
        std::chrono::milliseconds limit = default_wait_limit) const;

 private:
    // The kind of the current fault.
    enum class fault_kind : std::uint8_t
    {
        none = 0,
        transport = 1,
        credentials_expired = 2
    };

    // One message in the channel.
    struct held_message
    {
        status_change_message message;
        // The time at which a received message becomes visible again.
        test_clock::duration visible_at{0};
    };

    // Throws the error of the current fault or of an absent channel. The
    // caller must hold mutex_.
    void
    throw_if_fault_locked() const;

    // Puts change in the queue with a new receipt. The caller must hold
    // mutex_.
    void
    enqueue_locked(versioned_job_record change);

    // Puts each received message whose visibility timeout ended back in
    // the queue. The caller must hold mutex_.
    void
    restore_visible_locked();

    // Wakes a receive that waits, and each waiter of a wait control.
    void
    wake_receiver();

    std::string const name_;
    test_clock& clock_;
    test_clock::duration const visibility_timeout_;

    // Locks all members below it, except the atomics.
    mutable std::mutex mutex_;
    mutable std::condition_variable changed_;
    std::deque<status_change_message> queue_;
    std::vector<versioned_job_record> reorder_buffer_;
    std::map<std::string, held_message> in_flight_;
    std::size_t next_receipt_{0};
    std::size_t generation_{1};
    std::size_t drop_left_{0};
    std::size_t duplicate_left_{0};
    std::size_t reorder_size_{0};
    fault_kind fault_{fault_kind::none};
    bool absent_{false};
    bool interrupted_{false};
    bool waiting_{false};
    std::size_t receive_calls_{0};
    std::size_t delivered_{0};
    std::vector<versioned_job_record> delivered_changes_;
    std::size_t acknowledged_{0};
    std::size_t dropped_{0};

    // True when a receive that waits must examine the channel again. The
    // test clock uses this flag as the stop flag of the wait.
    std::atomic<bool> wake_{false};
};

// Plays the fan-out of the AWS side for the fake job store. It holds one
// fake_status_channel for each client id. The name of each channel is the
// prefix, then the client id, as make_status_channel_name gives it.
//
// The hub and a handle from open_channel() share the ownership of a
// channel. Thus, a channel stays valid while a pool or a test uses it.
//
// All members are safe to call from more than one thread.
class fake_channel_hub
{
 public:
    // Makes a hub with no channels. The channels get the time from clock.
    // The caller must keep clock valid for the life of the hub and of each
    // handle.
    explicit fake_channel_hub(
        test_clock& clock, std::string prefix = "fake-status-");

    // Returns the channel of client_id. Makes the channel when it does not
    // exist.
    fake_status_channel&
    channel_for(std::string const& client_id);

    // Returns a handle to the channel with the name channel_name, for the
    // make_status_channel factory. The handle forwards each call to the
    // channel of the hub. Throws std::invalid_argument when channel_name
    // does not start with the prefix of the hub.
    std::unique_ptr<status_channel_intf>
    open_channel(std::string const& channel_name);

    // Sends change to the channel of each client in trackers.
    void
    fan_out(
        versioned_job_record const& change,
        std::set<std::string> const& trackers);

    std::string const&
    prefix() const;

 private:
    // Returns the shared channel of client_id. Makes it when it does not
    // exist.
    std::shared_ptr<fake_status_channel>
    shared_channel_for(std::string const& client_id);

    test_clock& clock_;
    std::string const prefix_;

    // Locks channels_.
    mutable std::mutex mutex_;
    std::map<std::string, std::shared_ptr<fake_status_channel>> channels_;
};

} // namespace cradle

#endif
