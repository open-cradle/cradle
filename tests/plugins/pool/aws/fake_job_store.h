#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_JOB_STORE_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_JOB_STORE_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/aws_key_conventions.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

class fake_channel_hub;

// A fault that a test can inject into a job store.
enum class job_store_fault : std::uint8_t
{
    // Each port method throws aws_transport_error.
    transport = 0,
    // Each port method throws aws_credentials_expired_error.
    credentials_expired = 1
};

// A port method that a test can make fail with no effect on the other
// methods.
enum class job_store_method : std::uint8_t
{
    register_tracker = 0,
    get_record = 1,
    detach_tracker = 2
};

// The time at which the hook of fake_job_store::set_last_detach_hook runs,
// relative to the R1 transaction of a last detach.
enum class detach_race_order : std::uint8_t
{
    // After the read of the tracker list and the record, and before the
    // transaction. Thus, a tracker entry that the hook adds makes the
    // transaction fail, and the run continues.
    before_transaction = 0,
    // After the transaction applied. Thus, a reader that the hook starts
    // reads cancelled.
    after_transaction = 1
};

// An in-memory fake of the authoritative job store, for tests only. It holds
// the in-flight entries, the job records, and the tracker lists. It obeys
// these rules:
// - create_run makes the entry, the record, and the tracker entry in one
//   step. Exactly one concurrent first call gives created.
// - A status write is a conditional write. The store accepts it only when
//   the held record is not terminal and the new version is the held
//   version plus 1.
// - A terminal status does not change.
// When the test gives a hub, the store sends each record that it writes to
// the fake status channel of each tracker of the job, through
// fake_channel_hub::fan_out. This is the fan-out of the AWS side. The store
// never writes into a local status mirror.
//
// All members are safe to call from more than one thread.
class fake_job_store : public authoritative_job_store_intf
{
 public:
    explicit fake_job_store(std::string name = "fake_job_store");

    std::string const&
    name() const override;

    cppcoro::task<create_run_result>
    create_run(
        request_key key,
        versioned_job_record initial,
        std::string client) override;

    cppcoro::task<bool>
    replace_stale_run(
        request_key key,
        job_id stale_id,
        versioned_job_record initial,
        std::string client) override;

    cppcoro::task<void>
    register_tracker(job_id id, std::string client) override;

    cppcoro::task<void>
    unregister_tracker(job_id id, std::string client) override;

    // Does the procedure of the AWS side, with at most detach_retry_max
    // passes. Each pass reads the tracker list and the record, and then
    // does one conditional step:
    // - client has no tracker entry: not_tracked.
    // - the record is terminal or absent: removes the entry. Gives
    //   last_run_terminal when no entry remains, or else others_remain.
    //   The record does not change.
    // - client has the only entry, cancel_if_last is true, and the record
    //   is live: the R1 transaction. It removes the entry and writes
    //   cancelled at the next version in one step. The step fails when a
    //   different tracker entry or a different record version occurs
    //   after the read. Then the next pass starts.
    // - else: removes the entry and gives others_remain. When
    //   cancel_if_last is false and this was the last entry of a live run,
    //   the run continues with no tracker entry.
    // No channel gets the cancel, because the tracker list is empty after
    // the transaction. After the last pass, throws aws_transport_error.
    cppcoro::task<detach_outcome>
    detach_tracker(
        job_id id, std::string client, bool cancel_if_last) override;

    cppcoro::task<std::optional<versioned_job_record>>
    get_record(job_id id) override;

    cppcoro::task<std::vector<snapshot_item>>
    get_records(std::vector<job_id> ids) override;

    // Test control: gives the hub to which the store sends each write. A
    // null value stops the fan-out.
    void
    set_hub(std::shared_ptr<fake_channel_hub> hub);

    // Test control: returns the hub of the store, or null.
    std::shared_ptr<fake_channel_hub>
    hub() const;

    // Test control: when fault has a value, each port method throws the
    // matching error until the next call with an empty value. A call that
    // throws still counts as a call.
    void
    set_fault(std::optional<job_store_fault> fault);

    // Test control: writes next as the AWS side does, with the conditional
    // write rule of this store. Returns true when the store accepted the
    // write. Then sends next to the channel of each tracker. A fault does
    // not apply to this member.
    cppcoro::task<bool>
    write_status(versioned_job_record next);

    // The attempt bound of the store when a test does not set one.
    static constexpr std::uint32_t default_attempt_bound{3};

    // Test control: writes the result of an interruption of job id, as the
    // AWS side does. The held record must not be terminal.
    // - When the held attempt is below the attempt bound, the store writes
    //   a requeue: queued, the next attempt, the next version, and the
    //   wait reason "retry".
    // - Else, the store writes failed at the next version, with the same
    //   attempt, failure_kind attempt_bound_reached, and the error text of
    //   set_bound_error_text().
    // Returns the record that the store wrote. Returns std::nullopt when
    // the store holds no live record of id, or when it refused the write.
    // A fault does not apply to this member.
    cppcoro::task<std::optional<versioned_job_record>>
    write_interruption(job_id id);

    // Test control: sets the attempt bound of write_interruption(). The
    // value must be 1 or more.
    void
    set_attempt_bound(std::uint32_t bound);

    // Test control: returns the attempt bound of write_interruption().
    std::uint32_t
    attempt_bound() const;

    // Test control: sets the error text of a failed record at the attempt
    // bound. When text is std::nullopt, the store writes a text that
    // states the job id, the reason, and the attempt. An empty text is
    // permitted. Then the record has no error text.
    void
    set_bound_error_text(std::optional<std::string> text);

    // Test control: removes the record of id, as the expiry of a record on
    // the AWS side does. The in-flight entry and the tracker entries stay.
    // No message goes to a channel. Returns false when the store holds no
    // record of id. A fault does not apply to this member.
    bool
    expire_record(job_id const& id);

    // Test control: returns the number of ids of each get_records call, in
    // call order. The list includes the calls that threw.
    std::vector<std::size_t>
    get_records_batch_sizes() const;

    // Test control: returns the held record of id, or std::nullopt. This
    // member does not count as a get_record call.
    std::optional<versioned_job_record>
    peek_record(job_id const& id) const;

    // Test control: returns the id of the in-flight entry of key, or
    // std::nullopt.
    std::optional<job_id>
    peek_id(request_key const& key) const;

    // Test control: tells if client has a tracker entry for id.
    bool
    is_tracker(job_id const& id, std::string const& client) const;

    // Test control: returns the number of records that the store holds.
    std::size_t
    record_count() const;

    // Test control: the number of calls of each counted port method.
    std::size_t
    create_run_calls() const;

    std::size_t
    get_record_calls() const;

    std::size_t
    get_records_calls() const;

    std::size_t
    unregister_tracker_calls() const;

    std::size_t
    register_tracker_calls() const;

    std::size_t
    replace_stale_run_calls() const;

    std::size_t
    detach_tracker_calls() const;

    // The maximum number of passes of detach_tracker.
    static constexpr int detach_retry_max{5};

    // Test control: the next last detach that does the R1 transaction calls
    // action one time, at the time that order gives. The store holds no
    // lock while action runs. Thus, action can call each member of the
    // store, for example register_tracker, or the submit of a pool on this
    // store. An empty action removes the hook.
    void
    set_last_detach_hook(
        detach_race_order order, std::function<void()> action);

    // Test control: the next count calls of method throw the error of
    // fault. When land_first is true, a register_tracker call adds the
    // tracker entry before it throws. A call that throws still counts as a
    // call. These faults apply before the fault of set_fault().
    void
    fail_next_calls(
        job_store_method method,
        std::size_t count,
        job_store_fault fault = job_store_fault::transport,
        bool land_first = false);

    // Test control: the next count replace_stale_run calls return false
    // and change nothing, as when a different writer changed the entry
    // first.
    void
    refuse_next_replacements(std::size_t count);

    // Test control: sets the creation time of the in-flight entry of key.
    // Returns false when the store holds no entry of key.
    bool
    set_created_at(
        request_key const& key, std::chrono::system_clock::time_point time);

    // Test control: sets the state of the in-flight entry of key. Returns
    // false when the store holds no entry of key.
    bool
    set_entry_state(request_key const& key, inflight_entry_state state);

    // Test control: sets the status of the record of id, at the next
    // version, with no conditional write rule and no fan-out. Returns
    // false when the store holds no record of id.
    bool
    set_record_status(job_id const& id, job_status status);

    // Test control: returns the in-flight entry of key, or std::nullopt.
    std::optional<inflight_entry>
    peek_entry(request_key const& key) const;

    // Test control: returns the tracker entries of id. The result is a set,
    // thus each client occurs one time at most.
    std::set<std::string>
    trackers(job_id const& id) const;

 private:
    // The armed fault of one port method.
    struct method_fault
    {
        std::size_t count{0};
        job_store_fault fault{job_store_fault::transport};
        bool land_first{false};
    };

    // The hook of set_last_detach_hook.
    struct detach_hook
    {
        detach_race_order order{detach_race_order::before_transaction};
        std::function<void()> action;
    };

    // Takes the hook when its order is order, or returns std::nullopt.
    std::optional<detach_hook>
    take_detach_hook(detach_race_order order);

    // Does the R1 transaction of a last detach: when client has the only
    // tracker entry of id, and the record has the version of read and is
    // not terminal, removes the entry and writes cancelled at the next
    // version. Returns false and changes nothing when a condition fails.
    bool
    try_last_detach_transaction(
        job_id const& id,
        std::string const& client,
        versioned_job_record const& read);

    // Throws the error of fault.
    [[noreturn]] void
    throw_fault(job_store_fault fault) const;

    // Takes one armed fault of method, or returns std::nullopt.
    std::optional<method_fault>
    take_method_fault(job_store_method method);

    // Throws the injected fault, if there is one.
    void
    throw_if_fault() const;

    // Sends record to the channel of each tracker of the job, if there is
    // a hub. The caller must hold mutex_. Thus, the channels get the
    // writes of one job in the order of the writes.
    void
    fan_out_locked(versioned_job_record const& record);

    // Makes the entry, the record, and the tracker entry. The caller must
    // hold mutex_.
    void
    insert_run_locked(
        request_key const& key,
        versioned_job_record const& initial,
        std::string const& client);

    std::string const name_;

    // Locks all members below it.
    mutable std::mutex mutex_;
    std::map<request_key, inflight_entry> entries_;
    std::map<job_id, versioned_job_record> records_;
    std::map<job_id, std::set<std::string>> trackers_;
    std::shared_ptr<fake_channel_hub> hub_;
    std::optional<job_store_fault> fault_;
    std::vector<std::size_t> batch_sizes_;
    std::map<job_store_method, method_fault> method_faults_;
    std::size_t refusals_left_{0};
    std::optional<detach_hook> detach_hook_;
    std::uint32_t attempt_bound_{default_attempt_bound};
    std::optional<std::string> bound_error_text_;

    std::atomic<std::size_t> create_run_calls_{0};
    std::atomic<std::size_t> register_tracker_calls_{0};
    std::atomic<std::size_t> replace_stale_run_calls_{0};
    std::atomic<std::size_t> get_record_calls_{0};
    std::atomic<std::size_t> get_records_calls_{0};
    std::atomic<std::size_t> unregister_tracker_calls_{0};
    std::atomic<std::size_t> detach_tracker_calls_{0};
};

} // namespace cradle

#endif
