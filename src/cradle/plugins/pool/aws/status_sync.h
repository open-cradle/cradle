#ifndef CRADLE_PLUGINS_POOL_AWS_STATUS_SYNC_H
#define CRADLE_PLUGINS_POOL_AWS_STATUS_SYNC_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>

namespace cradle {

class authoritative_job_store_intf;
class local_status_mirror;

// The state of the status sync component.
enum class sync_state : std::uint8_t
{
    // The component does not run.
    stopped = 0,
    // The component loads the persisted state. A later version uses this
    // state.
    loading = 1,
    // The component applies the held messages or a snapshot. A later
    // version uses this state.
    catching_up = 2,
    // Receives from the channel complete with no fault. The mirror entries
    // are confirmed.
    live = 3,
    // A receive failed. The mirror entries are unconfirmed. The component
    // tries the receive again.
    disconnected = 4,
    // The entries stayed unconfirmed for the staleness window, or the
    // credentials expired. A later version uses this state.
    degraded = 5
};

// The settings of the status sync component.
struct status_sync_settings
{
    // The longest time that one receive waits for messages. The value must
    // be in the range 1 to 20 seconds.
    std::chrono::seconds receive_wait{20};

    // The time for which a non-terminal entry can stay unconfirmed before
    // the mirror gives an error for it. The mirror uses this value.
    std::chrono::seconds staleness_window{300};

    // The longest time for which the held messages of the channel are
    // sufficient for a catch-up. A later version uses this value.
    std::chrono::hours offline_window{72};

    // The longest time of one catch-up. A later version uses this value.
    std::chrono::seconds resync_bound{120};

    // The time between two reconciliation sweeps. The value 0 turns the
    // sweep off.
    std::chrono::seconds reconcile_interval{900};

    // The largest number of records that one sweep reads. The value 0 turns
    // the sweep off.
    std::size_t reconcile_batch_max{100};

    // The longest wait between two receive tries after a fault. The value
    // must be 1 second or more.
    std::chrono::seconds retry_backoff_cap{60};
};

// The background component that keeps the local status mirror current. It
// receives status changes from the status channel of the client, and
// applies each change to the mirror by version.
//
// The component runs on its own thread, from start() until shutdown(). It
// gets all times from the injected clock, and it does all waits through
// the clock and the channel. Thus, a test with a manual clock and a fake
// channel does not wait on the real time.
//
// The rules are:
// - It acknowledges a message only after the mirror accepted it. A message
//   for a job that the mirror does not track, or a message that is not
//   later than the held record, is accepted and thus acknowledged too.
// - Each receive that completes with no fault makes all mirror entries
//   confirmed, and puts the component in the live state.
// - A receive that fails makes all mirror entries unconfirmed, and puts
//   the component in the disconnected state. The reason is
//   credentials_expired for expired credentials. For all other faults, the
//   reason is disconnected. The component then waits for a backoff time
//   on the clock, and tries the receive again. The backoff time starts at
//   1 second, and doubles after each fault, to a maximum of
//   retry_backoff_cap. A receive with no fault sets it to 1 second again.
// - In the live state, after each reconcile_interval, the component reads
//   a batch of tracked non-terminal records from the authoritative job
//   store, and applies them by version. One batch has
//   reconcile_batch_max records or less. Each sweep continues after the
//   last job of the previous sweep, thus all tracked jobs get a turn. This
//   sweep finds a change that the channel did not deliver.
//
// The component does not own the objects that it refers to. They must stay
// valid until shutdown() completes or the component is destroyed.
//
// The members are safe to call from more than one thread.
class status_sync
{
 public:
    // Makes a stopped component. Throws std::invalid_argument when
    // settings.receive_wait is not in the range 1 to 20 seconds, or when
    // settings.retry_backoff_cap is less than 1 second.
    status_sync(
        local_status_mirror& mirror,
        status_channel_intf& channel,
        authoritative_job_store_intf& jobs,
        clock_intf& clock,
        status_sync_settings settings);

    // Stops the component, as shutdown() does.
    ~status_sync();

    status_sync(status_sync const&) = delete;
    status_sync&
    operator=(status_sync const&)
        = delete;

    // Starts the thread of the component, and puts the component in the
    // live state. When the component is not in the stopped state, this
    // call does nothing.
    void
    start();

    // Stops the thread of the component and waits until it ends. The call
    // interrupts a receive that waits, and a backoff wait. The component
    // does not acknowledge a message that it did not apply. After this
    // call, the state is stopped, and the mirror entries do not change.
    // When the component is stopped, this call does nothing. The task
    // blocks the thread that runs it until the thread of the component
    // ends. A production receive can wait up to receive_wait after the
    // interrupt.
    cppcoro::task<void>
    shutdown();

    // Returns the current state.
    sync_state
    state() const;

    // Returns the settings.
    status_sync_settings const&
    settings() const;

 private:
    // Does the work of shutdown().
    void
    stop_thread();

    // The loop of the thread of the component.
    void
    run();

    // Applies each message to the mirror, then acknowledges the messages
    // that the mirror accepted. Throws when the acknowledgement fails.
    void
    apply_and_acknowledge(std::vector<status_change_message> messages);

    // Makes all mirror entries unconfirmed with reason, and puts the
    // component in the disconnected state.
    void
    enter_disconnected(staleness_reason reason);

    // Makes all mirror entries unconfirmed after an error that ended the
    // loop of the thread. The state becomes disconnected. This member does
    // not throw.
    void
    stop_after_error();

    // Reads one batch of tracked non-terminal records and applies them. A
    // fault of the read is logged, and does not change the state.
    void
    sweep();

    // Returns the ids of the next sweep batch, and moves the sweep cursor.
    std::vector<job_id>
    next_sweep_batch();

    // Returns true when the sweep is on.
    bool
    sweep_enabled() const;

    local_status_mirror& mirror_;
    status_channel_intf& channel_;
    authoritative_job_store_intf& jobs_;
    clock_intf& clock_;
    status_sync_settings const settings_;

    // Serializes start() and shutdown().
    std::mutex control_mutex_;

    std::atomic<sync_state> state_{sync_state::stopped};

    // True when shutdown() requests the thread to end.
    std::atomic<bool> stop_{false};

    std::thread thread_;

    // The last job id of the previous sweep. Only the thread of the
    // component uses this member.
    std::optional<job_id> sweep_cursor_;
};

} // namespace cradle

#endif
