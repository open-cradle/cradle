#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_JOB_STORE_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_JOB_STORE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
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

    // The port defines no outcome when this is the last tracker entry, the
    // record is not terminal, and cancel_if_last is false. In that case,
    // this fake removes the tracker entry and throws std::logic_error.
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

 private:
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

    std::atomic<std::size_t> create_run_calls_{0};
    std::atomic<std::size_t> get_record_calls_{0};
    std::atomic<std::size_t> get_records_calls_{0};
    std::atomic<std::size_t> unregister_tracker_calls_{0};
};

} // namespace cradle

#endif
