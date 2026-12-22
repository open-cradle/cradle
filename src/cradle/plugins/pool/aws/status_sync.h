#ifndef CRADLE_PLUGINS_POOL_AWS_STATUS_SYNC_H
#define CRADLE_PLUGINS_POOL_AWS_STATUS_SYNC_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/plugins/pool/aws/clock_intf.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

class ac_intf;
class authoritative_job_store_intf;
class local_status_mirror;

// The state of the status sync component.
enum class sync_state : std::uint8_t
{
    // The component does not run.
    stopped = 0,
    // The component loads the persisted state of the mirror.
    loading = 1,
    // The component applies the held messages, or a snapshot of the
    // tracked jobs, and then the messages that the channel holds.
    catching_up = 2,
    // Receives from the channel complete with no fault. The mirror entries
    // are confirmed.
    live = 3,
    // A receive or a catch-up failed. The mirror entries are unconfirmed.
    // The component tries the receive again.
    disconnected = 4,
    // The entries stayed unconfirmed for the staleness window, or the
    // credentials expired. The mirror entries are unconfirmed. The
    // component tries the receive again.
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
    // sufficient for a catch-up. After a longer time, a catch-up reads a
    // snapshot of the tracked jobs.
    std::chrono::hours offline_window{72};

    // The longest time of one catch-up. A catch-up that takes more time
    // fails, and the component goes to the disconnected state.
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

    // The longest wait of each receive in a catch-up. A receive that gives
    // no message in this time ends the drain of a catch-up. The value must
    // be in the range 0 to 20 seconds. The value 0 makes each such receive
    // return at once. No config key sets this value.
    std::chrono::seconds catch_up_receive_wait{1};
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
// - start() puts the component in the loading state. The component loads
//   the persisted state of the mirror, then goes to catching_up.
// - A catch-up has these steps. 1: Receive one time, and hold the
//   messages. 2: Choose the path. The buffered path is used only when the
//   channel generation is equal to the last known generation, the time
//   since the last confirmation is less than offline_window, and the load
//   gave no unreadable entries. Otherwise, the snapshot path is used.
//   3: On the snapshot path, read the records of the tracked non-terminal
//   jobs and of the unreadable jobs in batches, and apply them by version.
//   For an absent record, look up the request key in the action cache. A
//   hit gives a succeeded record with that digest. A miss marks the job
//   lost. 4: Apply the held messages, then receive and apply until a
//   receive gives no message. 5: Make all entries confirmed, record the
//   confirmation, and go to live. A catch-up that fails, or that takes
//   more than resync_bound, puts the component in disconnected.
// - It acknowledges a message only after the mirror accepted it. A message
//   for a job that the mirror does not track, or a message that is not
//   later than the held record, is accepted and thus acknowledged too.
// - In the live state, each receive that completes with no fault makes all
//   mirror entries confirmed. The component persists the confirmation at
//   most one time in each confirmation_record_interval.
// - A transport fault makes all mirror entries unconfirmed with the reason
//   disconnected, and puts the component in disconnected. Expired
//   credentials make all mirror entries unconfirmed with the reason
//   credentials_expired, and put the component in degraded at once. When
//   the component stays in disconnected for staleness_window, it goes to
//   degraded.
// - In disconnected and degraded, the component waits for a backoff time
//   on the clock, then tries one receive again. The backoff time starts at
//   1 second, and doubles after each fault, to a maximum of
//   retry_backoff_cap. Thus, the number of tries in a period with no
//   connection is bounded. A receive with no fault starts a catch-up, with
//   the reason resynchronizing. A catch-up that completes sets the backoff
//   time to 1 second again.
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
    // The shortest time between two persisted confirmations in the live
    // state. TENTATIVE value.
    static constexpr std::chrono::seconds confirmation_record_interval{60};

    // The largest number of ids in one snapshot read of a catch-up.
    static constexpr std::size_t snapshot_batch_max{100};

    // Makes a stopped component. The component looks up the request key of
    // a lost record in ac, and persists the confirmation through
    // persistence. Throws std::invalid_argument when settings.receive_wait
    // is not in the range 1 to 20 seconds, when
    // settings.catch_up_receive_wait is not in the range 0 to 20 seconds,
    // or when settings.retry_backoff_cap is less than 1 second.
    status_sync(
        local_status_mirror& mirror,
        status_channel_intf& channel,
        authoritative_job_store_intf& jobs,
        ac_intf& ac,
        tracked_job_store& persistence,
        clock_intf& clock,
        status_sync_settings settings);

    // Makes a stopped component as the constructor above does, with no
    // action cache, and with the persistence of mirror. With no action
    // cache, each absent record in a snapshot marks its job lost. This
    // form is temporary, for the callers of the earlier interface.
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
    // loading state. The thread loads the persisted state of the mirror,
    // and then does a catch-up. When the component is not in the stopped
    // state, this call does nothing.
    void
    start();

    // Stops the thread of the component and waits until it ends. The call
    // interrupts a receive that waits, and a wait on the clock. A load, a
    // snapshot read, or an action cache read continues until it ends; then
    // the thread ends. The component does not acknowledge a message that
    // it did not apply. After this call, the state is stopped, and the
    // mirror entries do not change. When the component is stopped, this
    // call does nothing. The task blocks the thread that runs it until the
    // thread of the component ends. A production receive can wait up to
    // receive_wait after the interrupt.
    cppcoro::task<void>
    shutdown();

    // Does shutdown(), makes all mirror entries unconfirmed with the
    // reason resynchronizing, and starts the thread again. The thread then
    // does a catch-up, with no new load. When the component did not load
    // the persisted state yet, the thread loads it first. Use this member
    // after a new login, or after the AWS side made the channel again.
    cppcoro::task<void>
    restart();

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

    // Starts the thread. The state becomes loading when the component did
    // not load the persisted state yet, and catching_up otherwise. The
    // caller must hold control_mutex_, and the thread must not run.
    void
    start_thread();

    // The loop of the thread of the component.
    void
    run();

    // Loads the persisted state of the mirror, and keeps the values that
    // the path choice of a catch-up needs. Throws when the load throws.
    void
    load_state();

    // Does one catch-up, by the steps in the class comment. When
    // after_fault is true, the state changes to catching_up only after the
    // first receive gives no fault. Throws on a fault, and when the
    // catch-up takes more than resync_bound.
    void
    catch_up(bool after_fault);

    // Returns true when a catch-up can use the buffered path for a channel
    // with the given generation.
    bool
    can_use_buffered_path(std::string const& generation) const;

    // Reads the records of the tracked non-terminal jobs and of the
    // unreadable jobs in batches, and applies them. Throws on a fault, and
    // when the time is after deadline.
    void
    apply_snapshot(clock_intf::time_point deadline);

    // Applies one record of a snapshot. A record of an unreadable job
    // starts to track the job, as confirmed.
    void
    apply_snapshot_record(
        versioned_job_record record,
        std::map<job_id, request_key> const& unreadable);

    // Handles a job whose record is absent from a snapshot: looks up the
    // request key in the action cache. A hit applies a succeeded record
    // with the digest. A miss marks the job lost.
    void
    resolve_absent_record(
        job_id const& id, std::map<job_id, request_key> const& unreadable);

    // Applies held, then receives and applies until a receive gives no
    // message. When held is empty and must_receive is false, does
    // nothing. Throws on a fault, and when the time is after deadline.
    void
    drain(
        std::vector<status_change_message> held,
        bool must_receive,
        clock_intf::time_point deadline);

    // Persists the known channel generation and the current time. When
    // force is false, does nothing until confirmation_record_interval
    // passed since the last persisted confirmation. A fault is logged, and
    // does not change the state.
    void
    record_confirmation(bool force);

    // Does one receive in the live state, applies the messages, and makes
    // the entries confirmed. Starts a sweep when it is due. Throws on a
    // fault.
    void
    live_cycle(clock_intf::time_point& next_sweep);

    // Changes the state and the mirror entries after a fault with reason.
    void
    handle_fault(staleness_reason reason);

    // Waits on the clock until backoff passed. When the component stays in
    // disconnected for staleness_window during the wait, it goes to
    // degraded. Returns early on a stop request.
    void
    wait_backoff(clock_intf::duration backoff);

    // Throws an internal stop signal when shutdown() requested a stop.
    void
    throw_if_stopped() const;

    // Applies each message to the mirror, then acknowledges the messages
    // that the mirror accepted. Throws when the acknowledgement fails.
    void
    apply_and_acknowledge(std::vector<status_change_message> messages);

    // Makes all mirror entries unconfirmed with reason, and puts the
    // component in the disconnected state.
    void
    enter_disconnected(staleness_reason reason);

    // Puts the component in the degraded state. When reason has a value,
    // makes all mirror entries unconfirmed with that reason first.
    void
    enter_degraded(std::optional<staleness_reason> reason);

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
    // The action cache for absent records. Null for the temporary form of
    // the constructor.
    ac_intf* const ac_;
    tracked_job_store& persistence_;
    clock_intf& clock_;
    status_sync_settings const settings_;

    // Serializes start(), shutdown(), and restart().
    std::mutex control_mutex_;

    std::atomic<sync_state> state_{sync_state::stopped};

    // True when shutdown() requests the thread to end.
    std::atomic<bool> stop_{false};

    std::thread thread_;

    // The members below are used by the thread of the component, and by
    // restart() only when the thread does not run.

    // The last job id of the previous sweep.
    std::optional<job_id> sweep_cursor_;

    // True after a load of the persisted state completed.
    bool loaded_{false};

    // The unreadable jobs of the load. A catch-up that completes clears
    // the list.
    std::vector<tracked_job> pending_unreadable_;

    // The last known channel generation: from the load, or from the last
    // catch-up that completed.
    std::optional<std::string> known_generation_;

    // The persisted time of the last confirmation, from the load. A
    // catch-up that completes clears it.
    std::optional<std::chrono::system_clock::time_point>
        loaded_last_confirmed_;

    // The clock time of the last confirmation in this process.
    std::optional<clock_intf::time_point> last_confirmed_at_;

    // The clock time of the last persisted confirmation.
    std::optional<clock_intf::time_point> last_recorded_at_;

    // The clock time at which the entries stopped to be confirmed. Empty
    // while the component is live.
    std::optional<clock_intf::time_point> unconfirmed_since_;
};

} // namespace cradle

#endif
