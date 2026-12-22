#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <cstddef>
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
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/aws_key_conventions.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "fault_injecting_mutable_store.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][inflight_sharing]";

// A start delay that the test ends only when it moves the clock. Thus, a
// run stays queued until the test releases it.
constexpr std::chrono::hours held_start_delay{1};

using tracker_set = std::set<std::string>;
using status_step = std::pair<std::uint64_t, job_status>;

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
        make_blob(std::string(32, 's')),
        small_value,
        env.options().input_size_boundary);
}

// Returns the version and the status of each change of job id, in order.
std::vector<status_step>
steps_of(std::vector<versioned_job_record> const& changes, job_id const& id)
{
    std::vector<status_step> steps;
    for (auto const& change : changes)
    {
        if (change.record.id == id)
        {
            steps.emplace_back(change.version, change.record.status);
        }
    }
    return steps;
}

// Returns the pattern of the persisted entry keys of pool_name.
std::string
entry_pattern(std::string const& pool_name)
{
    return "aws_mirror/" + pool_name + "/entry/*";
}

} // namespace

TEST_CASE("in-flight sharing: a second client attaches to a live run", tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_b{"durable_b"};
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b", &durable_b)};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/attach", 21)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/attach", 21)};
    REQUIRE(job_a.key == job_b.key);
    auto& jobs{backend.jobs()};

    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    job_id const attached{cppcoro::sync_wait(b.pool().submit(job_b.spec))};

    // One create_run call made the run. The second client attached to it.
    REQUIRE(attached == id);
    REQUIRE(jobs.create_run_calls() == 2);
    REQUIRE(jobs.record_count() == 1);
    REQUIRE(jobs.register_tracker_calls() == 1);
    REQUIRE(jobs.get_record_calls() == 1);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(jobs.unregister_tracker_calls() == 0);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    REQUIRE(a.dispatch().dispatch_calls() == 1);
    REQUIRE(b.dispatch().dispatch_calls() == 0);

    // The mirror of b holds the record of the read, as confirmed, and the
    // mirror persisted the entry.
    auto const seeded{b.mirror().find_entry(id)};
    REQUIRE(seeded.has_value());
    REQUIRE(seeded->confirmation == confirmation_state::confirmed);
    REQUIRE(seeded->applied.version == 1);
    REQUIRE(seeded->applied.record.status == job_status::queued);
    auto const view_b{b.status_view().find_job_status(job_b.key)};
    REQUIRE(view_b.has_value());
    REQUIRE(view_b->id == id);
    REQUIRE(view_b->confidence == status_confidence::confirmed);
    auto const state{reload(durable_b, b.options().pool_name)};
    REQUIRE(state.unreadable.empty());
    REQUIRE(state.entries.size() == 1);
    REQUIRE(state.entries[0].applied.record.id == id);
    REQUIRE(state.entries[0].key == job_b.key);

    // The run starts. Each client observes it through its own channel and
    // its own mirror.
    backend.clock().advance(held_start_delay);
    non_caching_request_resolution_context ctx_a{a.resources()};
    non_caching_request_resolution_context ctx_b{b.resources()};
    job_record const end_a{
        cppcoro::sync_wait(observe_until_terminal(ctx_a, a.pool(), id))};
    job_record const end_b{
        cppcoro::sync_wait(observe_until_terminal(ctx_b, b.pool(), id))};
    REQUIRE(end_a.status == job_status::succeeded);
    REQUIRE(end_b.status == job_status::succeeded);
    REQUIRE(end_a.output_digest == end_b.output_digest);
    REQUIRE(a.wait_for_status_sync());
    REQUIRE(b.wait_for_status_sync());

    // Client a got each write. Client b got the seed from its read, then
    // each later write. Thus, both saw the same sequence.
    std::vector<status_step> const expected{
        {1, job_status::queued},
        {2, job_status::running},
        {3, job_status::succeeded}};
    REQUIRE(steps_of(a.channel().delivered_changes(), id) == expected);
    std::vector<status_step> seen_b{
        {seeded->applied.version, seeded->applied.record.status}};
    for (auto const& step : steps_of(b.channel().delivered_changes(), id))
    {
        seen_b.push_back(step);
    }
    REQUIRE(seen_b == expected);

    // Both clients read the same result.
    auto const content{
        cppcoro::sync_wait(b.pool().cas().get(end_b.output_digest))};
    REQUIRE(content.has_value());
    REQUIRE(
        to_string(deserialize_value<blob>(*content))
        == "concat[" + std::string(32, 's') + "]:21");
    REQUIRE(a.dispatch().dispatch_calls() == 1);
    REQUIRE(b.dispatch().dispatch_calls() == 0);
}

TEST_CASE("in-flight sharing: concurrent first submits make one run", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    fake_aws_pool_env c{client_options(backend, "client_c")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    seri_catalog cat_c{c.resources().get_seri_registry()};
    auto& jobs{backend.jobs()};

    int const rounds{10};
    for (int round = 0; round != rounds; ++round)
    {
        INFO("round " << round);
        std::string const uuid{"inflight/concurrent/" + std::to_string(round)};
        auto const job_a{make_shared_job(a, cat_a, uuid, round)};
        auto const job_b{make_shared_job(b, cat_b, uuid, round)};
        auto const job_c{make_shared_job(c, cat_c, uuid, round)};
        REQUIRE(job_a.key == job_b.key);
        REQUIRE(job_a.key == job_c.key);

        // The three threads start their submit at the same time.
        std::promise<void> go;
        std::shared_future<void> const gate{go.get_future().share()};
        auto submit_on_thread
            = [&](fake_aws_pool_env& env, concat_job const& job) {
                  return std::async(std::launch::async, [&env, &job, gate] {
                      gate.wait();
                      return cppcoro::sync_wait(env.pool().submit(job.spec));
                  });
              };
        auto future_a{submit_on_thread(a, job_a)};
        auto future_b{submit_on_thread(b, job_b)};
        auto future_c{submit_on_thread(c, job_c)};
        go.set_value();
        job_id const id_a{future_a.get()};
        job_id const id_b{future_b.get()};
        job_id const id_c{future_c.get()};

        REQUIRE(id_a == id_b);
        REQUIRE(id_a == id_c);
        REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{id_a});
        REQUIRE(
            jobs.trackers(id_a)
            == tracker_set{"client_a", "client_b", "client_c"});
        auto const n{static_cast<std::size_t>(round + 1)};
        REQUIRE(jobs.record_count() == n);
        REQUIRE(jobs.create_run_calls() == 3 * n);
        REQUIRE(jobs.register_tracker_calls() == 2 * n);
        REQUIRE(jobs.replace_stale_run_calls() == 0);
        REQUIRE(
            a.dispatch().dispatch_calls() + b.dispatch().dispatch_calls()
                + c.dispatch().dispatch_calls()
            == n);
    }
}

TEST_CASE("in-flight sharing: a stale entry gives a new run", tag)
{
    fake_aws_backend backend;
    auto options_b{client_options(backend, "client_b")};
    options_b.inflight_stale_after_h = 13;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{options_b};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/stale", 31)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/stale", 31)};
    auto& jobs{backend.jobs()};
    job_id const old_id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    auto const now{std::chrono::system_clock::now()};

    SECTION("the record is failed")
    {
        REQUIRE(jobs.set_record_status(old_id, job_status::failed));
    }
    SECTION("the record is cancelled")
    {
        REQUIRE(jobs.set_record_status(old_id, job_status::cancelled));
    }
    SECTION("the entry is closing")
    {
        REQUIRE(
            jobs.set_entry_state(job_a.key, inflight_entry_state::closing));
    }
    SECTION("the queued run is older than the age limit")
    {
        REQUIRE(jobs.set_created_at(job_a.key, now - std::chrono::hours{14}));
    }
    SECTION("the record is absent after the grace period")
    {
        REQUIRE(jobs.expire_record(old_id));
        REQUIRE(jobs.set_created_at(job_a.key, now - std::chrono::minutes{2}));
    }

    job_id const new_id{cppcoro::sync_wait(b.pool().submit(job_b.spec))};

    // The next submitter replaced the run, and made the new run.
    REQUIRE(new_id != old_id);
    REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{new_id});
    REQUIRE(jobs.replace_stale_run_calls() == 1);
    REQUIRE(jobs.register_tracker_calls() == 1);
    REQUIRE(jobs.trackers(new_id) == tracker_set{"client_b"});
    REQUIRE_FALSE(jobs.is_tracker(old_id, "client_b"));
    REQUIRE(jobs.is_tracker(old_id, "client_a"));
    auto const record{jobs.peek_record(new_id)};
    REQUIRE(record.has_value());
    REQUIRE(record->record.status == job_status::queued);
    REQUIRE(record->version == 1);
    REQUIRE(record->attempt == 1);
    auto const entry{jobs.peek_entry(job_a.key)};
    REQUIRE(entry.has_value());
    REQUIRE(entry->state == inflight_entry_state::open);
    REQUIRE(b.dispatch().dispatch_calls() == 1);
    REQUIRE(a.dispatch().dispatch_calls() == 1);

    // The mirror of b tracks only the new run.
    REQUIRE_FALSE(b.mirror().find_entry(old_id).has_value());
    auto const view_b{b.status_view().find_job_status(job_b.key)};
    REQUIRE(view_b.has_value());
    REQUIRE(view_b->id == new_id);
    REQUIRE(view_b->status == job_status::queued);
    REQUIRE(view_b->confidence == status_confidence::confirmed);

    // A later submitter attaches to the new run.
    job_id const again{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(again == new_id);
    REQUIRE(jobs.trackers(new_id) == tracker_set{"client_a", "client_b"});
    REQUIRE(jobs.replace_stale_run_calls() == 1);
}

TEST_CASE("in-flight sharing: a live entry with an old record attaches", tag)
{
    fake_aws_backend backend;
    auto options_b{client_options(backend, "client_b")};
    options_b.inflight_stale_after_h = 13;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{options_b};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/old_live", 41)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/old_live", 41)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    auto const now{std::chrono::system_clock::now()};

    SECTION("a queued run inside the age limit")
    {
        REQUIRE(jobs.set_created_at(job_a.key, now - std::chrono::hours{12}));
    }
    SECTION("a succeeded run older than the age limit")
    {
        backend.clock().advance(held_start_delay);
        non_caching_request_resolution_context ctx{a.resources()};
        REQUIRE(
            cppcoro::sync_wait(observe_until_terminal(ctx, a.pool(), id))
                .status
            == job_status::succeeded);
        REQUIRE(jobs.set_created_at(job_a.key, now - std::chrono::hours{20}));
    }

    job_id const attached{cppcoro::sync_wait(b.pool().submit(job_b.spec))};
    REQUIRE(attached == id);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(jobs.record_count() == 1);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    REQUIRE(b.dispatch().dispatch_calls() == 0);
    auto const held{jobs.peek_record(id)};
    REQUIRE(held.has_value());
    auto const view_b{b.status_view().find_job_status(job_b.key)};
    REQUIRE(view_b.has_value());
    REQUIRE(view_b->status == held->record.status);
    REQUIRE(view_b->confidence == status_confidence::confirmed);
}

TEST_CASE("in-flight sharing: an absent record inside the grace period", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/grace", 51)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/grace", 51)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};

    // The entry is new, thus its age is much less than the grace period
    // of 60 seconds.
    REQUIRE(jobs.expire_record(id));
    job_id const attached{cppcoro::sync_wait(b.pool().submit(job_b.spec))};

    REQUIRE(attached == id);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    REQUIRE(b.dispatch().dispatch_calls() == 0);

    // The mirror of b holds a placeholder: queued, at version 0, and not
    // confirmed. Thus, the first record that arrives applies.
    auto const placeholder{b.mirror().find_entry(id)};
    REQUIRE(placeholder.has_value());
    REQUIRE(placeholder->confirmation == confirmation_state::unconfirmed);
    REQUIRE(placeholder->applied.version == 0);
    REQUIRE(placeholder->applied.record.id == id);
    REQUIRE(placeholder->applied.record.key == job_b.key);
    REQUIRE(placeholder->applied.record.status == job_status::queued);
}

TEST_CASE("in-flight sharing: the retries of a replacement end", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/retries", 61)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/retries", 61)};
    auto& jobs{backend.jobs()};
    job_id const old_id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(jobs.set_record_status(old_id, job_status::failed));
    std::size_t const passes{1 + aws_pool::max_stale_replace_retries};
    REQUIRE(passes == 4);

    SECTION("each pass fails")
    {
        jobs.refuse_next_replacements(passes);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(b.pool().submit(job_b.spec)),
            aws_transport_error);

        REQUIRE(jobs.replace_stale_run_calls() == passes);
        REQUIRE(jobs.register_tracker_calls() == passes);
        REQUIRE(jobs.create_run_calls() == 1 + passes);
        REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{old_id});
        REQUIRE(jobs.trackers(old_id) == tracker_set{"client_a"});
        REQUIRE(jobs.record_count() == 1);
        REQUIRE(b.dispatch().dispatch_calls() == 0);
        REQUIRE_FALSE(b.mirror().find_entry(old_id).has_value());
        REQUIRE_FALSE(b.status_view().find_job_status(job_b.key).has_value());
    }
    SECTION("the last pass succeeds")
    {
        jobs.refuse_next_replacements(passes - 1);
        job_id const new_id{cppcoro::sync_wait(b.pool().submit(job_b.spec))};

        REQUIRE(new_id != old_id);
        REQUIRE(jobs.replace_stale_run_calls() == passes);
        REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{new_id});
        REQUIRE(jobs.trackers(new_id) == tracker_set{"client_b"});
        REQUIRE(jobs.trackers(old_id) == tracker_set{"client_a"});
        REQUIRE(b.dispatch().dispatch_calls() == 1);
        REQUIRE(b.mirror().find_entry(new_id).has_value());
    }
}

TEST_CASE("in-flight sharing: a failed attach leaves no tracker entry", tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_b{"durable_b"};
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b", &durable_b)};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/fail_attach", 71)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/fail_attach", 71)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    auto const held{jobs.peek_record(id)};
    REQUIRE(held.has_value());
    auto submit_b = [&] { cppcoro::sync_wait(b.pool().submit(job_b.spec)); };

    SECTION("register_tracker fails")
    {
        jobs.fail_next_calls(job_store_method::register_tracker, 1);
        REQUIRE_THROWS_AS(submit_b(), aws_transport_error);
    }
    SECTION("register_tracker fails after the entry landed")
    {
        jobs.fail_next_calls(
            job_store_method::register_tracker,
            1,
            job_store_fault::transport,
            true);
        REQUIRE_THROWS_AS(submit_b(), aws_transport_error);
    }
    SECTION("register_tracker gives a credential expiry")
    {
        jobs.fail_next_calls(
            job_store_method::register_tracker,
            1,
            job_store_fault::credentials_expired,
            true);
        REQUIRE_THROWS_AS(submit_b(), aws_credentials_expired_error);
    }
    SECTION("get_record fails")
    {
        jobs.fail_next_calls(job_store_method::get_record, 1);
        REQUIRE_THROWS_AS(submit_b(), aws_transport_error);
    }
    SECTION("the mirror cannot persist the entry")
    {
        b.mirror_faults().fail_next_put(
            entry_pattern(b.options().pool_name), false);
        REQUIRE_THROWS_AS(submit_b(), injected_put_error);
        REQUIRE(b.mirror_faults().pending_faults() == 0);
    }

    // The clean-up removed the tracker entry of b. The run of a did not
    // change.
    REQUIRE(jobs.unregister_tracker_calls() == 1);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a"});
    REQUIRE(jobs.peek_id(job_a.key) == std::optional<job_id>{id});
    auto const after{jobs.peek_record(id)};
    REQUIRE(after.has_value());
    REQUIRE(after->version == held->version);
    REQUIRE(after->record.status == held->record.status);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
    REQUIRE(b.dispatch().dispatch_calls() == 0);

    // The mirror of b does not hold the job, and its persisted list is
    // empty.
    REQUIRE_FALSE(b.mirror().find_entry(id).has_value());
    REQUIRE_FALSE(b.status_view().find_job_status(job_b.key).has_value());
    auto const state{reload(durable_b, b.options().pool_name)};
    REQUIRE(state.entries.empty());
    REQUIRE(state.unreadable.empty());

    // A later submit with no fault attaches.
    job_id const attached{cppcoro::sync_wait(b.pool().submit(job_b.spec))};
    REQUIRE(attached == id);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
}

TEST_CASE("in-flight sharing: a repeated submit keeps the tracking", tag)
{
    fake_aws_backend backend;
    memory_mutable_store_impl durable_a{"durable_a"};
    memory_mutable_store_impl durable_b{"durable_b"};
    fake_aws_pool_env a{client_options(backend, "client_a", &durable_a)};
    fake_aws_pool_env b{client_options(backend, "client_b", &durable_b)};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    auto const job_a{make_shared_job(a, cat_a, "inflight/repeat", 81)};
    auto const job_b{make_shared_job(b, cat_b, "inflight/repeat", 81)};
    auto& jobs{backend.jobs()};
    job_id const id{cppcoro::sync_wait(a.pool().submit(job_a.spec))};
    REQUIRE(cppcoro::sync_wait(b.pool().submit(job_b.spec)) == id);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});

    // The client that repeats the submit: a made the run, and b attached.
    bool const repeat_on_a{GENERATE(true, false)};
    auto& env{repeat_on_a ? a : b};
    auto const& job{repeat_on_a ? job_a : job_b};
    auto& durable{repeat_on_a ? durable_a : durable_b};
    INFO("repeat on " << env.options().client_id);
    auto submit_again
        = [&] { return cppcoro::sync_wait(env.pool().submit(job.spec)); };

    SECTION("the repeated submit succeeds")
    {
        REQUIRE(submit_again() == id);
    }
    SECTION("register_tracker fails")
    {
        jobs.fail_next_calls(
            job_store_method::register_tracker,
            1,
            job_store_fault::transport,
            true);
        REQUIRE_THROWS_AS(submit_again(), aws_transport_error);
    }
    SECTION("get_record fails")
    {
        jobs.fail_next_calls(job_store_method::get_record, 1);
        REQUIRE_THROWS_AS(submit_again(), aws_transport_error);
    }
    SECTION("the mirror cannot persist the entry")
    {
        env.mirror_faults().fail_next_put(
            entry_pattern(env.options().pool_name), false);
        REQUIRE_THROWS_AS(submit_again(), injected_put_error);
        REQUIRE(env.mirror_faults().pending_faults() == 0);
    }

    // The earlier tracking stays: the tracker entry, the mirror entry, and
    // the persisted entry. The tracker set holds each client one time.
    REQUIRE(jobs.unregister_tracker_calls() == 0);
    REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});
    REQUIRE(jobs.record_count() == 1);
    REQUIRE(env.mirror().find_entry(id).has_value());
    auto const view{env.status_view().find_job_status(job.key)};
    REQUIRE(view.has_value());
    REQUIRE(view->id == id);
    auto const state{reload(durable, env.options().pool_name)};
    REQUIRE(state.entries.size() == 1);
    REQUIRE(state.entries[0].applied.record.id == id);
    REQUIRE(a.dispatch().dispatch_calls() == 1);
    REQUIRE(b.dispatch().dispatch_calls() == 0);
}

TEST_CASE("in-flight sharing: a resolve cannot see the attach", tag)
{
    fake_aws_backend backend;
    fake_aws_pool_env a{client_options(backend, "client_a")};
    fake_aws_pool_env b{client_options(backend, "client_b")};
    seri_catalog cat_a{a.resources().get_seri_registry()};
    seri_catalog cat_b{b.resources().get_seri_registry()};
    reset_mixed_tree_counts();

    // The mixed tree has a pooled leaf with a blob and an int input, a
    // pooled leaf with a string, a double, and a 64-bit int input, and a
    // non-pooled leaf with an int input.
    mixed_tree_inputs const in;
    std::string const& pool_name{a.options().pool_name};
    auto tree_a{make_mixed_tree(cat_a, "inflight/tree", pool_name, in)};
    auto tree_b{make_mixed_tree(cat_b, "inflight/tree", pool_name, in)};
    REQUIRE(tree_a.second.concat == tree_b.second.concat);
    REQUIRE(tree_a.second.describe == tree_b.second.describe);
    std::vector<request_key> const keys{
        tree_a.second.concat, tree_a.second.describe};
    auto& jobs{backend.jobs()};

    auto resolve_on_thread = [](fake_aws_pool_env& env, auto const& root) {
        return std::async(std::launch::async, [&env, &root] {
            non_caching_request_resolution_context ctx{env.resources()};
            return to_string(cppcoro::sync_wait(resolve_request(ctx, root)));
        });
    };
    // Client a makes both runs. They stay queued.
    auto result_a{resolve_on_thread(a, tree_a.first)};
    release_jobs_on_exit release_a{a.dispatch(), backend.clock()};
    auto tracked_by = [&](fake_aws_pool_env& env) {
        for (auto const& key : keys)
        {
            auto const id{jobs.peek_id(key)};
            if (!id || !env.mirror().find_entry(*id))
            {
                return false;
            }
        }
        return true;
    };
    REQUIRE(wait_for_condition([&] { return tracked_by(a); }));

    // Client b resolves the same tree while the runs are live. It attaches
    // to both runs.
    auto result_b{resolve_on_thread(b, tree_b.first)};
    release_jobs_on_exit release_b{b.dispatch(), backend.clock()};
    REQUIRE(wait_for_condition([&] { return tracked_by(b); }));
    REQUIRE(jobs.create_run_calls() == 4);
    REQUIRE(jobs.record_count() == 2);
    for (auto const& key : keys)
    {
        REQUIRE(
            jobs.trackers(*jobs.peek_id(key))
            == tracker_set{"client_a", "client_b"});
    }

    // The runs start. Both resolves give the result of a resolve with no
    // shared run.
    backend.clock().advance(held_start_delay);
    REQUIRE(
        result_a.wait_for(std::chrono::seconds{30})
        == std::future_status::ready);
    REQUIRE(
        result_b.wait_for(std::chrono::seconds{30})
        == std::future_status::ready);
    std::string const expected{expected_mixed_tree_result(in)};
    REQUIRE(result_a.get() == expected);
    REQUIRE(result_b.get() == expected);

    // Each pooled leaf ran one time, on the dispatch of a.
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(mixed_tree_describe_runs == 1);
    REQUIRE(mixed_tree_inline_runs == 2);
    REQUIRE(a.dispatch().dispatch_calls() == 2);
    REQUIRE(b.dispatch().dispatch_calls() == 0);
    REQUIRE(jobs.replace_stale_run_calls() == 0);
}
