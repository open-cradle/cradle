#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_RESYNC_FIXTURE_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_RESYNC_FIXTURE_H

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "test_clock.h"

namespace cradle {

// A job store for the sync component that sends each call to a fake job
// store. After a get_records call, it can run a hook one time. Thus, a test
// can write a change on the AWS side exactly between the snapshot read and
// the drain of a catch-up, or move the clock during a catch-up.
//
// All members are safe to call from more than one thread.
class hooked_job_store : public authoritative_job_store_intf
{
 public:
    explicit hooked_job_store(fake_job_store& inner) : inner_{inner}
    {
    }

    // Sets a hook that runs one time, after the next get_records call
    // read the records and before the call returns.
    void
    after_next_get_records(std::function<void()> hook)
    {
        std::scoped_lock lock{mutex_};
        hook_ = std::move(hook);
    }

    std::string const&
    name() const override
    {
        return inner_.name();
    }

    cppcoro::task<create_run_result>
    create_run(
        request_key key,
        versioned_job_record initial,
        std::string client) override
    {
        return inner_.create_run(
            std::move(key), std::move(initial), std::move(client));
    }

    cppcoro::task<bool>
    replace_stale_run(
        request_key key,
        job_id stale_id,
        versioned_job_record initial,
        std::string client) override
    {
        return inner_.replace_stale_run(
            std::move(key),
            std::move(stale_id),
            std::move(initial),
            std::move(client));
    }

    cppcoro::task<void>
    register_tracker(job_id id, std::string client) override
    {
        return inner_.register_tracker(std::move(id), std::move(client));
    }

    cppcoro::task<void>
    unregister_tracker(job_id id, std::string client) override
    {
        return inner_.unregister_tracker(std::move(id), std::move(client));
    }

    cppcoro::task<detach_outcome>
    detach_tracker(job_id id, std::string client, bool cancel_if_last) override
    {
        return inner_.detach_tracker(
            std::move(id), std::move(client), cancel_if_last);
    }

    cppcoro::task<std::optional<versioned_job_record>>
    get_record(job_id id) override
    {
        return inner_.get_record(std::move(id));
    }

    cppcoro::task<std::vector<snapshot_item>>
    get_records(std::vector<job_id> ids) override
    {
        auto items{co_await inner_.get_records(std::move(ids))};
        std::function<void()> hook;
        {
            std::scoped_lock lock{mutex_};
            hook = std::exchange(hook_, {});
        }
        if (hook)
        {
            hook();
        }
        co_return items;
    }

 private:
    fake_job_store& inner_;
    std::mutex mutex_;
    std::function<void()> hook_;
};

// The client id of the resync tests.
inline std::string const resync_client{"client_a"};

// The pool name of the persisted state of the resync tests.
inline std::string const resync_pool{"resync_pool"};

// The staleness window of the mirror and of the sync component.
inline constexpr std::chrono::seconds resync_window{300};

// Returns the settings of the sync component of the resync tests: the
// default values, with the staleness window of the mirror, and a catch-up
// receive wait of 0 s. The test clock moves only when a test moves it,
// thus a catch-up receive must not wait on the clock.
inline status_sync_settings
make_resync_settings()
{
    status_sync_settings settings;
    settings.staleness_window = resync_window;
    settings.catch_up_receive_wait = std::chrono::seconds{0};
    return settings;
}

// Makes a record of job id with the given status and version. The request
// key is "leaf/" followed by id. A succeeded record has the output digest
// "digest-of-" followed by id.
inline versioned_job_record
make_resync_record(job_id const& id, job_status status, std::uint64_t version)
{
    versioned_job_record value;
    value.record.id = id;
    value.record.key = "leaf/" + id;
    value.record.pool_name = resync_pool;
    value.record.status = status;
    value.version = version;
    value.attempt = 1;
    if (status == job_status::succeeded)
    {
        value.record.output_digest = "digest-of-" + id;
    }
    return value;
}

// A status sync component with an action cache and a durable store, on a
// fake channel, a fake job store, and a manual clock. A restart of the
// client process destroys the persistence, the mirror, and the sync
// component, and makes them again on the same durable store. The AWS side
// (the hub, the channel, the job store, and the action cache) stays. No
// test waits on the real time: each test moves the clock, and waits for
// the state or for the receive count of the channel.
struct resync_fixture
{
    // The objects of the AWS side and the durable store must outlive the
    // objects of the client process, thus they come first.
    test_clock clock;
    test_clock_ref clock_ref{clock};
    std::shared_ptr<fake_channel_hub> hub{
        std::make_shared<fake_channel_hub>(clock)};
    fake_job_store jobs{"resync_jobs"};
    hooked_job_store hooked{jobs};
    fake_status_channel& channel{hub->channel_for(resync_client)};
    memory_ac_impl ac{"resync_ac"};
    memory_mutable_store_impl durable{"resync_durable"};
    status_sync_settings settings;

    // The objects of the client process.
    std::unique_ptr<tracked_job_store> persistence;
    std::unique_ptr<local_status_mirror> mirror;
    std::unique_ptr<status_sync> sync;

    explicit resync_fixture(status_sync_settings s = make_resync_settings())
        : settings{s}
    {
        jobs.set_hub(hub);
        open_process();
    }

    // Each test stops the sync component through shutdown(). This is a
    // second stop for a test that fails before its own stop.
    ~resync_fixture()
    {
        close_process();
    }

    resync_fixture(resync_fixture const&) = delete;
    resync_fixture&
    operator=(resync_fixture const&)
        = delete;

    // Makes the objects of a new client process on the durable store. The
    // sync component reads the snapshots through hooked.
    void
    open_process()
    {
        persistence
            = std::make_unique<tracked_job_store>(durable, resync_pool);
        mirror = std::make_unique<local_status_mirror>(
            "resync_mirror", *persistence, jobs, resync_window, clock_ref);
        sync = std::make_unique<status_sync>(
            *mirror, channel, hooked, ac, *persistence, clock_ref, settings);
    }

    // Stops the sync component through shutdown(), and destroys the
    // objects of the client process. The durable store keeps its values.
    void
    close_process()
    {
        if (sync)
        {
            cppcoro::sync_wait(sync->shutdown());
        }
        sync.reset();
        mirror.reset();
        persistence.reset();
    }

    // Closes the client process, and opens a new one.
    void
    restart_process()
    {
        close_process();
        open_process();
    }

    // Starts the sync component, and waits until its first live receive
    // waits.
    void
    start()
    {
        sync->start();
        REQUIRE(wait_for_sync_state(*sync, sync_state::live));
        REQUIRE(channel.wait_for_idle_receive() != 0);
    }

    // Stops the sync component through shutdown().
    void
    stop()
    {
        cppcoro::sync_wait(sync->shutdown());
        REQUIRE(sync->state() == sync_state::stopped);
    }

    // Makes a run of id for this client in the job store, and tracks it in
    // the mirror as confirmed, as aws_pool::submit does. The mirror
    // persists the entry and the index.
    void
    start_job(job_id const& id)
    {
        auto const initial{make_resync_record(id, job_status::queued, 1)};
        auto const result{cppcoro::sync_wait(
            jobs.create_run(initial.record.key, initial, resync_client))};
        REQUIRE(result.outcome == create_run_outcome::created);
        cppcoro::sync_wait(
            mirror->track(initial, confirmation_state::confirmed));
    }

    // Writes next into the job store, as the AWS side does. The store
    // sends it to the channel of each tracker.
    void
    write(versioned_job_record const& next)
    {
        REQUIRE(cppcoro::sync_wait(jobs.write_status(next)));
    }

    // Blocks until the sync component applied each message, and waits for
    // the next message.
    void
    wait_idle()
    {
        REQUIRE(channel.wait_for_idle_receive() != 0);
    }

    // Persists a last confirmation at the wall-clock time now minus
    // offline, with the current channel generation. Call this member only
    // while the client process is closed. The next load then gives an
    // offline time of about offline.
    void
    set_offline_time(std::chrono::hours offline)
    {
        tracked_job_store store{durable, resync_pool};
        auto const generation{cppcoro::sync_wait(channel.generation())};
        cppcoro::sync_wait(store.record_confirmation(
            generation, std::chrono::system_clock::now() - offline));
    }

    std::optional<pool_job_status>
    status(job_id const& id) const
    {
        return mirror->find_job_status("leaf/" + id);
    }

    // Gives the record that the mirror returns for id, decoded.
    std::optional<job_record>
    get(job_id const& id)
    {
        auto const bytes{cppcoro::sync_wait(mirror->get(job_record_key(id)))};
        if (!bytes)
        {
            return std::nullopt;
        }
        return deserialize_job_record(*bytes);
    }

    // Waits until the sync component is in state.
    void
    wait_for_state(sync_state state)
    {
        REQUIRE(wait_for_sync_state(*sync, state));
    }
};

// Requires that the status view of id has the given status, confidence,
// and reason.
inline void
require_resync_status(
    resync_fixture const& f,
    job_id const& id,
    job_status status,
    status_confidence confidence,
    staleness_reason reason)
{
    auto const view{f.status(id)};
    REQUIRE(view.has_value());
    REQUIRE(view->status == status);
    REQUIRE(view->confidence == confidence);
    REQUIRE(view->reason == reason);
}

} // namespace cradle

#endif
