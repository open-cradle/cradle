#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/resolve/resolve_pool.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"

using namespace cradle;

// Per-client cancel of a shared run, with two or three clients on one fake
// AWS side (fake_aws_backend). Each client has its own client id, its own
// status channel, and its own mirror. No test waits on the real time. Each
// environment stops its status sync component when the test ends.

namespace {

char const tag[] = "[plugins][pool][aws][shared_run_cancel]";

// A start delay that the test ends only when it moves the clock. Thus, a
// run stays queued until the test releases it.
constexpr std::chrono::hours held_start_delay{1};

// The simulated provider time of a run that must stay running.
constexpr std::chrono::hours long_run{2};

using tracker_set = std::set<std::string>;

// Returns the options of one client on backend. Each run that the client
// makes stays queued until the test moves the clock. When durable is not
// null, the mirror of the client persists to durable.
fake_aws_pool_options
client_options(
    fake_aws_backend& backend,
    std::string client_id,
    memory_mutable_store_impl* durable = nullptr)
{
    fake_aws_pool_options options;
    options.backend = &backend;
    options.client_id = std::move(client_id);
    options.start_delay = held_start_delay;
    options.mirror_durable = durable;
    return options;
}

// Loads the persisted state of pool_name from durable through a new store,
// as after a restart.
loaded_state
reload(memory_mutable_store_impl& durable, std::string const& pool_name)
{
    tracked_job_store fresh{durable, pool_name};
    return cppcoro::sync_wait(fresh.load());
}

// Builds the concat job of uuid for the pool of env. The job has a blob
// input above the input size boundary and an int input. Two clients that
// call this function with the same uuid and value get the same request
// key.
concat_job
make_shared_job(
    fake_aws_pool_env& env,
    seri_catalog& cat,
    std::string const& uuid,
    int small_value)
{
    return make_concat_job(
        cat,
        env.pool(),
        uuid,
        make_blob(std::string(32, 'k')),
        small_value,
        env.options().input_size_boundary);
}

// Returns the status that the view of env shows for key. The view must
// have an entry for key.
job_status
view_status(fake_aws_pool_env& env, request_key const& key)
{
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    return status->status;
}

// Returns the id that the view of env shows for key. The view must have an
// entry for key.
job_id
view_id(fake_aws_pool_env& env, request_key const& key)
{
    auto const status{env.status_view().find_job_status(key)};
    REQUIRE(status.has_value());
    return status->id;
}

// Tells if the channel of env delivered a change of job id at version.
bool
delivered_version(
    fake_aws_pool_env& env, job_id const& id, std::uint64_t version)
{
    for (auto const& change : env.channel().delivered_changes())
    {
        if (change.record.id == id && change.version == version)
        {
            return true;
        }
    }
    return false;
}

// Requires that the job store holds the record of id with status at
// version.
void
require_record(
    fake_job_store& jobs,
    job_id const& id,
    job_status status,
    std::uint64_t version)
{
    auto const record{jobs.peek_record(id)};
    REQUIRE(record.has_value());
    REQUIRE(record->record.status == status);
    REQUIRE(record->version == version);
}

// Requires that the mirror of env holds an entry for id with the given
// detached flag.
void
require_detached(fake_aws_pool_env& env, job_id const& id, bool detached)
{
    auto const entry{env.mirror().find_entry(id)};
    REQUIRE(entry.has_value());
    REQUIRE(entry->detached == detached);
}

// Returns the status at which the resolve path observes job id through the
// pool of env.
job_status
observed_status(fake_aws_pool_env& env, job_id const& id)
{
    non_caching_request_resolution_context ctx{env.resources()};
    return cppcoro::sync_wait(observe_until_terminal(ctx, env.pool(), id))
        .status;
}

// Runs the submit of job on env on a different thread, and returns the
// id. A hook of the job store uses this function, thus the submit does
// not run inside the coroutine of the cancel.
job_id
submit_on_thread(fake_aws_pool_env& env, concat_job const& job)
{
    return std::async(
               std::launch::async,
               [&env, &job] {
                   return cppcoro::sync_wait(env.pool().submit(job.spec));
               })
        .get();
}

} // namespace

TEST_CASE("shared-run cancellation: one cancel detaches only that client", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    fake_aws_pool_env c{client_options(backend, "client_c")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    seri_catalog cat_c{c.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/one", 41)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/one", 41)};
    auto const job_c{make_shared_job(c, cat_c, "cancel/one", 41)};
    auto& jobs{backend.jobs()};

    // The three clients share one run. The run starts and stays running.
    a.dispatch().set_run_duration(long_run);
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    REQUIRE(cppcoro::sync_wait(c.pool().submit(job_c.spec)) == id);
    REQUIRE(
        jobs.trackers(id) == tracker_set{"client_a", "client_b", "client_c"});
    backend.clock().advance(held_start_delay);
    REQUIRE(
        wait_for_condition([&] { return a.dispatch().started_jobs() == 1; }));
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(b.wait_for_status_sync());
    REQUIRE(c.wait_for_status_sync());
    REQUIRE(view_status(a, job_a.key) == job_status::running);

    cppcoro::sync_wait(a.pool().cancel(id));

    // Only client a detached. The run continues for b and c.
    REQUIRE(jobs.detach_tracker_calls() == 1);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_b", "client_c"});
    require_record(jobs, id, job_status::running, 2);
    require_detached(a, id, true);
    require_detached(b, id, false);
    require_detached(c, id, false);
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
    REQUIRE(view_status(b, job_b.key) == job_status::running);
    REQUIRE(view_status(c, job_c.key) == job_status::running);

    // The run ends succeeded. Clients b and c see the end. Client a gets
    // no message for it, and its view stays cancelled.
    backend.clock().advance(long_run);
    a.dispatch().wait_until_idle();
    REQUIRE(a.dispatch().finished_jobs() == 1);
    require_record(jobs, id, job_status::succeeded, 3);
    REQUIRE(b.wait_for_status_sync());
    REQUIRE(c.wait_for_status_sync());
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(view_status(b, job_b.key) == job_status::succeeded);
    REQUIRE(view_status(c, job_c.key) == job_status::succeeded);
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
    REQUIRE_FALSE(delivered_version(a, id, 3));
    REQUIRE(delivered_version(b, id, 3));
    REQUIRE(observed_status(a, id) == job_status::cancelled);
    REQUIRE(observed_status(b, id) == job_status::succeeded);
    REQUIRE(observed_status(c, id) == job_status::succeeded);
    REQUIRE(a.dispatch().dispatch_calls() == 1);
}

TEST_CASE("shared-run cancellation: the last cancel cancels the run", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    fake_aws_pool_env c{client_options(backend, "client_c")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    seri_catalog cat_c{c.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/last", 42)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/last", 42)};
    auto const job_c{make_shared_job(c, cat_c, "cancel/last", 42)};
    auto& jobs{backend.jobs()};

    a.dispatch().set_run_duration(long_run);
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    REQUIRE(cppcoro::sync_wait(c.pool().submit(job_c.spec)) == id);
    backend.clock().advance(held_start_delay);
    REQUIRE(
        wait_for_condition([&] { return a.dispatch().started_jobs() == 1; }));
    REQUIRE(c.wait_for_status_sync());

    // The first two cancels do not change the record.
    cppcoro::sync_wait(a.pool().cancel(id));
    cppcoro::sync_wait(b.pool().cancel(id));
    require_record(jobs, id, job_status::running, 2);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_c"});
    REQUIRE(view_status(c, job_c.key) == job_status::running);

    // The last cancel writes cancelled at the next version.
    cppcoro::sync_wait(c.pool().cancel(id));
    REQUIRE(jobs.detach_tracker_calls() == 3);
    REQUIRE(jobs.trackers(id).empty());
    require_record(jobs, id, job_status::cancelled, 3);
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
    REQUIRE(view_status(b, job_b.key) == job_status::cancelled);
    REQUIRE(view_status(c, job_c.key) == job_status::cancelled);

    // No channel gets the cancel, because no tracker entry remains.
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(b.wait_for_status_sync());
    REQUIRE(c.wait_for_status_sync());
    REQUIRE_FALSE(delivered_version(a, id, 3));
    REQUIRE_FALSE(delivered_version(b, id, 3));
    REQUIRE_FALSE(delivered_version(c, id, 3));

    // The worker cannot write its result over the cancelled status.
    backend.clock().advance(long_run);
    a.dispatch().wait_until_idle();
    REQUIRE(a.dispatch().finished_jobs() == 0);
    require_record(jobs, id, job_status::cancelled, 3);
    REQUIRE(observed_status(c, id) == job_status::cancelled);
    REQUIRE(jobs.record_count() == 1);
}

TEST_CASE(
    "shared-run cancellation: an attach during the last cancel does not "
    "join a cancelled run",
    tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/race", 43)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/race", 43)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a"});

    std::optional<job_id> attached;
    SECTION("the registration lands before the transaction")
    {
        // Client b registers and reads a live record. The transaction then
        // fails, and the next pass keeps the run for b.
        jobs.set_last_detach_hook(detach_race_order::before_transaction, [&] {
            attached = submit_on_thread(b, job_b);
        });
        cppcoro::sync_wait(a.pool().cancel(id));
        REQUIRE(attached.has_value());

        REQUIRE(*attached == id);
        require_record(jobs, id, job_status::queued, 1);
        REQUIRE(jobs.trackers(id) == tracker_set{"client_b"});
        REQUIRE(jobs.replace_stale_run_calls() == 0);
        REQUIRE(b.dispatch().dispatch_calls() == 0);
        REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
        REQUIRE(view_status(b, job_b.key) == job_status::queued);
        require_detached(b, id, false);

        // The run continues for b to its end.
        backend.clock().advance(held_start_delay);
        a.dispatch().wait_until_idle();
        REQUIRE(b.wait_for_status_sync());
        require_record(jobs, id, job_status::succeeded, 3);
        REQUIRE(view_status(b, job_b.key) == job_status::succeeded);
        REQUIRE(observed_status(b, id) == job_status::succeeded);
    }
    SECTION("the transaction lands before the registration")
    {
        // Client b registers after the transaction. Its read gives
        // cancelled. Thus, b removes its tracker entry and makes a new run.
        jobs.set_last_detach_hook(detach_race_order::after_transaction, [&] {
            attached = submit_on_thread(b, job_b);
        });
        cppcoro::sync_wait(a.pool().cancel(id));
        REQUIRE(attached.has_value());

        REQUIRE(*attached != id);
        require_record(jobs, id, job_status::cancelled, 2);
        REQUIRE(jobs.trackers(id).empty());
        REQUIRE(jobs.unregister_tracker_calls() == 1);
        REQUIRE(jobs.replace_stale_run_calls() == 1);
        REQUIRE(jobs.peek_id(job_a.key) == attached);
        require_record(jobs, *attached, job_status::queued, 1);
        REQUIRE(jobs.trackers(*attached) == tracker_set{"client_b"});
        REQUIRE(b.dispatch().dispatch_calls() == 1);
        REQUIRE(view_id(b, job_b.key) == *attached);
        REQUIRE(view_status(b, job_b.key) == job_status::queued);
        REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
        REQUIRE_FALSE(b.mirror().find_entry(id).has_value());

        // The new run goes to its end for b.
        backend.clock().advance(held_start_delay);
        b.dispatch().wait_until_idle();
        REQUIRE(b.wait_for_status_sync());
        require_record(jobs, *attached, job_status::succeeded, 3);
        REQUIRE(observed_status(b, *attached) == job_status::succeeded);
    }

    // In each order, the run that b joined is not cancelled.
    auto const joined{jobs.peek_record(*attached)};
    REQUIRE(joined.has_value());
    REQUIRE(joined->record.status != job_status::cancelled);
    REQUIRE(jobs.detach_tracker_calls() == 1);
}

TEST_CASE("shared-run cancellation: a held terminal status stays", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/terminal", 44)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/terminal", 44)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);

    // The run ends succeeded, and both mirrors apply the end.
    backend.clock().advance(held_start_delay);
    a.dispatch().wait_until_idle();
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(b.wait_for_status_sync());
    REQUIRE(view_status(a, job_a.key) == job_status::succeeded);

    // A cancel after succeeded detaches the client, and keeps succeeded.
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(jobs.trackers(id) == tracker_set{"client_b"});
    require_record(jobs, id, job_status::succeeded, 3);
    require_detached(a, id, true);
    REQUIRE(view_status(a, job_a.key) == job_status::succeeded);
    REQUIRE(observed_status(a, id) == job_status::succeeded);

    // The last cancel of a terminal run does not write the record.
    cppcoro::sync_wait(b.pool().cancel(id));
    REQUIRE(jobs.trackers(id).empty());
    require_record(jobs, id, job_status::succeeded, 3);
    REQUIRE(view_status(b, job_b.key) == job_status::succeeded);
    REQUIRE(jobs.detach_tracker_calls() == 2);
}

TEST_CASE(
    "shared-run cancellation: the canceller acknowledges and discards each "
    "later message of the job",
    tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/discard", 45)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/discard", 45)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    REQUIRE(a.wait_for_status_sync());
    cppcoro::sync_wait(a.pool().cancel(id));

    // A message that the fan-out sent before the detach arrives after it:
    // running at version 2.
    auto const held{jobs.peek_record(id)};
    REQUIRE(held.has_value());
    versioned_job_record late{*held};
    late.record.status = job_status::running;
    late.version = held->version + 1;
    auto const acknowledged{a.channel().acknowledged_count()};
    a.channel().send(late);
    REQUIRE(a.wait_for_status_sync());

    // The sync component received the message, acknowledged it, and did
    // not apply it.
    REQUIRE(delivered_version(a, id, 2));
    REQUIRE(a.channel().acknowledged_count() == acknowledged + 1);
    REQUIRE(a.channel().pending() == 0);
    auto const entry{a.mirror().find_entry(id)};
    REQUIRE(entry.has_value());
    REQUIRE(entry->detached);
    REQUIRE(entry->applied.version == 1);
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
    REQUIRE(
        cppcoro::sync_wait(a.mirror().apply(late))
        == apply_outcome::not_tracked);
}

TEST_CASE("shared-run cancellation: the detached flag survives a restart", tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_a{"durable_a"};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_b{make_shared_job(b, cat_b, "cancel/restart", 46)};
    auto& jobs{backend.jobs()};
    auto const options_a{client_options(backend, "client_a", &durable_a)};

    // Client b makes the run. Thus, the run goes on while a restarts.
    job_id const id{cppcoro::sync_wait(b.pool().submit(job_b.spec))};
    request_key key;
    {
        fake_aws_pool_env a{options_a};
        seri_catalog cat_a{a.resources().get_seri_registry()};
        auto const job_a{make_shared_job(a, cat_a, "cancel/restart", 46)};
        key = job_a.key;
        REQUIRE(cppcoro::sync_wait(a.pool().submit(job_a.spec)) == id);
        cppcoro::sync_wait(a.pool().cancel(id));
        a.stop_sync();
    }

    // The persisted entry is detached.
    auto const state{reload(durable_a, options_a.pool_name)};
    REQUIRE(state.unreadable.empty());
    REQUIRE(state.entries.size() == 1);
    REQUIRE(state.entries[0].applied.record.id == id);
    REQUIRE(state.entries[0].detached);

    // After the restart, the entry is detached, and a second cancel makes
    // no remote call.
    fake_aws_pool_env a{options_a};
    require_detached(a, id, true);
    REQUIRE(view_status(a, key) == job_status::cancelled);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_b"});
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(jobs.detach_tracker_calls() == 1);

    // The run ends for b. The view of a stays cancelled.
    backend.clock().advance(held_start_delay);
    b.dispatch().wait_until_idle();
    REQUIRE(b.wait_for_status_sync());
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(view_status(b, job_b.key) == job_status::succeeded);
    REQUIRE(view_status(a, key) == job_status::cancelled);
}

TEST_CASE(
    "shared-run cancellation: an unknown id and a second cancel make no "
    "remote call",
    tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/no_call", 47)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/no_call", 47)};
    auto const only_b{make_shared_job(b, cat_b, "cancel/only_b", -3)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    job_id const other{cppcoro::sync_wait(b.pool().submit(only_b.spec))};

    // An id that no client knows, and an id that only b tracks.
    cppcoro::sync_wait(a.pool().cancel("no-such-job"));
    cppcoro::sync_wait(a.pool().cancel(other));
    REQUIRE(jobs.detach_tracker_calls() == 0);
    REQUIRE(jobs.trackers(other) == tracker_set{"client_b"});

    // The first cancel calls the job store. The second does not.
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(jobs.detach_tracker_calls() == 1);
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(jobs.detach_tracker_calls() == 1);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_b"});
    require_record(jobs, id, job_status::queued, 1);
}

TEST_CASE(
    "shared-run cancellation: a job store error goes to the caller, and the "
    "mirror does not change",
    tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_a{"durable_a"};
    fake_aws_pool_env a{client_options(backend, "client_a", &durable_a)};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "cancel/error", 48)};
    auto const job_b{make_shared_job(b, cat_b, "cancel/error", 48)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);

    SECTION("an expired credential")
    {
        jobs.fail_next_calls(
            job_store_method::detach_tracker,
            1,
            job_store_fault::credentials_expired);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(a.pool().cancel(id)),
            aws_credentials_expired_error);
    }
    SECTION("a transport fault")
    {
        jobs.fail_next_calls(
            job_store_method::detach_tracker, 1, job_store_fault::transport);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(a.pool().cancel(id)), aws_transport_error);
    }

    // Nothing changed: not in the job store, not in the mirror, and not in
    // the persisted entry.
    REQUIRE(jobs.detach_tracker_calls() == 1);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    require_record(jobs, id, job_status::queued, 1);
    require_detached(a, id, false);
    REQUIRE(view_status(a, job_a.key) == job_status::queued);
    auto const state{reload(durable_a, a.options().pool_name)};
    REQUIRE(state.entries.size() == 1);
    REQUIRE_FALSE(state.entries[0].detached);

    // A later cancel with no fault detaches the client.
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(jobs.detach_tracker_calls() == 2);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_b"});
    require_detached(a, id, true);
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);
}

TEST_CASE("rejoin after cancel: a live run gives the same id", tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_a{"durable_a"};
    fake_aws_pool_env a{client_options(backend, "client_a", &durable_a)};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "rejoin/live", 51)};
    auto const job_b{make_shared_job(b, cat_b, "rejoin/live", 51)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(b.pool().submit(job_b.spec))};
    REQUIRE(cppcoro::sync_wait(a.pool().submit(job_a.spec)) == id);
    cppcoro::sync_wait(a.pool().cancel(id));
    REQUIRE(view_status(a, job_a.key) == job_status::cancelled);

    // The run is live for b. Thus, a attaches to it again, with the same
    // id. The detached flag is clear, also in the persisted entry.
    REQUIRE(cppcoro::sync_wait(a.pool().submit(job_a.spec)) == id);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    REQUIRE(jobs.record_count() == 1);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(a.dispatch().dispatch_calls() == 0);
    require_detached(a, id, false);
    REQUIRE(view_status(a, job_a.key) == job_status::queued);
    auto const state{reload(durable_a, a.options().pool_name)};
    REQUIRE(state.entries.size() == 1);
    REQUIRE_FALSE(state.entries[0].detached);

    // Client a follows the real status again, to the end of the run.
    backend.clock().advance(held_start_delay);
    b.dispatch().wait_until_idle();
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(delivered_version(a, id, 3));
    REQUIRE(view_status(a, job_a.key) == job_status::succeeded);
    non_caching_request_resolution_context ctx{a.resources()};
    job_record const end{
        cppcoro::sync_wait(observe_until_terminal(ctx, a.pool(), id))};
    REQUIRE(end.status == job_status::succeeded);
    auto const content{
        cppcoro::sync_wait(a.pool().cas().get(end.output_digest))};
    REQUIRE(content.has_value());
    REQUIRE(
        to_string(deserialize_value<blob>(*content))
        == "concat[" + std::string(32, 'k') + "]:51");
    REQUIRE(b.dispatch().dispatch_calls() == 1);
}

TEST_CASE(
    "rejoin after cancel: a run that the own last cancel ended gives a new "
    "id",
    tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "rejoin/cancelled", 52)};
    auto& jobs{backend.jobs()};
    job_id const old_id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    cppcoro::sync_wait(a.pool().cancel(old_id));
    require_record(jobs, old_id, job_status::cancelled, 2);

    // The cancelled run is stale. Thus, the next submit makes a new run.
    job_id const new_id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(new_id != old_id);
    REQUIRE(jobs.replace_stale_run_calls() == 1);
    REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{new_id});
    REQUIRE(jobs.trackers(old_id).empty());
    REQUIRE(jobs.trackers(new_id) == tracker_set{"client_a"});
    require_record(jobs, old_id, job_status::cancelled, 2);
    require_record(jobs, new_id, job_status::queued, 1);
    REQUIRE(a.dispatch().dispatch_calls() == 2);
    REQUIRE(view_id(a, job_a.key) == new_id);
    REQUIRE(view_status(a, job_a.key) == job_status::queued);
    require_detached(a, new_id, false);

    // The new run ends succeeded. The cancelled run writes nothing more.
    backend.clock().advance(held_start_delay);
    a.dispatch().wait_until_idle();
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(a.dispatch().finished_jobs() == 1);
    require_record(jobs, old_id, job_status::cancelled, 2);
    REQUIRE(observed_status(a, new_id) == job_status::succeeded);
}
