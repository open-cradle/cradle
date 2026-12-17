#include <cradle/inner/resolve/resolve_pool.h>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <cppcoro/task.hpp>

#include "../../support/inner_service.h"
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/poll_cadence.h>
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/requests/generic.h>
#include <cradle/inner/requests/value.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/inner/storage/digest.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/inner/storage/mutable_store_intf.h>

using namespace cradle;

namespace {

static char const tag[] = "[inner][pool][resolve]";

// In-test pool double that refers to real in-memory M1 stores it does not own.
// submit() records a per-job record (via serialize_job_record) into the
// mutable store; the status and any output digest come from a caller-supplied
// prototype. A submit counter lets a test prove the AC-hit short-circuit
// never dispatched a job. Entirely inner-lane; no plugins dependency.
class test_pool : public pool_intf
{
 public:
    test_pool(
        std::string name,
        cas_intf& cas,
        ac_intf& ac,
        mutable_store_intf& store)
        : name_{std::move(name)}, cas_{cas}, ac_{ac}, store_{store}
    {
    }

    std::string const&
    name() const override
    {
        return name_;
    }

    cas_intf&
    cas() override
    {
        return cas_;
    }

    ac_intf&
    ac() override
    {
        return ac_;
    }

    mutable_store_intf&
    mutable_store() override
    {
        return store_;
    }

    cppcoro::task<job_id>
    submit(job_spec spec) override
    {
        ++submit_count;
        job_id const id{"job-1"};
        job_record record{record_to_write};
        record.id = id;
        record.key = spec.key;
        record.pool_name = name_;
        co_await store_.put(job_record_key(id), serialize_job_record(record));
        co_return id;
    }

    cppcoro::task<void>
    cancel(job_id) override
    {
        co_return;
    }

    int submit_count{0};
    job_record record_to_write;

 private:
    std::string name_;
    cas_intf& cas_;
    ac_intf& ac_;
    mutable_store_intf& store_;
};

// In-memory mutable store that returns a non-terminal record for the observed
// key on its first polls and only a terminal record after a configured number
// of reads. It lets a test prove the observe loop iterates and terminates,
// exercising the context's schedule_after between polls.
class polling_mutable_store : public mutable_store_intf
{
 public:
    polling_mutable_store(
        std::string name,
        std::string key,
        mutable_value non_terminal,
        mutable_value terminal,
        int gets_before_terminal)
        : name_{std::move(name)},
          key_{std::move(key)},
          non_terminal_{std::move(non_terminal)},
          terminal_{std::move(terminal)},
          gets_before_terminal_{gets_before_terminal}
    {
    }

    std::string const&
    name() const override
    {
        return name_;
    }

    cppcoro::task<void>
    put(std::string, mutable_value) override
    {
        co_return;
    }

    cppcoro::task<std::optional<mutable_value>>
    get(std::string key) override
    {
        if (key == key_)
        {
            if (get_count_ < gets_before_terminal_)
            {
                ++get_count_;
                co_return non_terminal_;
            }
            co_return terminal_;
        }
        co_return std::nullopt;
    }

    cppcoro::task<bool>
    exists(std::string key) override
    {
        co_return key == key_;
    }

    int
    get_count() const
    {
        return get_count_;
    }

 private:
    std::string name_;
    std::string key_;
    mutable_value non_terminal_;
    mutable_value terminal_;
    int gets_before_terminal_;
    int get_count_{0};
};

// A local, synchronous context that records each delay that the observe loop
// gives to schedule_after. The delay does not wait, thus a test can examine a
// long backoff sequence quickly.
class delay_recording_context final : public virtual local_context_intf,
                                      public virtual sync_context_intf
{
 public:
    explicit delay_recording_context(inner_resources& resources)
        : resources_{resources}
    {
    }

    inner_resources&
    get_resources() override
    {
        return resources_;
    }

    bool
    remotely() const override
    {
        return false;
    }

    bool
    is_async() const override
    {
        return false;
    }

    std::string const&
    domain_name() const override
    {
        return domain_name_;
    }

    cppcoro::task<>
    schedule_after(std::chrono::milliseconds delay) override
    {
        delays.push_back(delay);
        co_return;
    }

    std::shared_ptr<data_owner>
    make_data_owner(std::size_t size, bool use_shared_memory) override
    {
        if (use_shared_memory)
        {
            throw not_implemented_error();
        }
        return make_shared_buffer(size);
    }

    void
    track_blob_file_writers() override
    {
    }

    void
    on_value_complete() override
    {
    }

    // The delays that the observe loop requested, in order.
    std::vector<std::chrono::milliseconds> delays;

 private:
    inner_resources& resources_;
    std::string domain_name_{"delay recording"};
};
static_assert(ValidFinalContext<delay_recording_context>);

// Makes resources from the inner test config. When a value is given, the
// function sets the related poll cadence key to that value.
std::unique_ptr<inner_resources>
make_cadence_resources(
    std::optional<std::size_t> initial_ms, std::optional<std::size_t> cap_ms)
{
    service_config_map config{make_inner_tests_config().get_config_map()};
    if (initial_ms)
    {
        config[pool_config_keys::POLL_INTERVAL_MS] = *initial_ms;
    }
    if (cap_ms)
    {
        config[pool_config_keys::POLL_MAX_INTERVAL_MS] = *cap_ms;
    }
    return std::make_unique<inner_resources>(service_config{config});
}

// Makes a polling store for the record of id. The record is queued for
// polls_before_terminal reads, and then succeeded with output digest d.
polling_mutable_store
make_backoff_store(
    job_id const& id, digest const& d, int polls_before_terminal)
{
    job_record queued;
    queued.id = id;
    queued.key = "leaf/cadence";
    queued.pool_name = "local";
    queued.status = job_status::queued;
    job_record succeeded{queued};
    succeeded.status = job_status::succeeded;
    succeeded.output_digest = d;
    return polling_mutable_store{
        "cadence_store",
        job_record_key(id),
        serialize_job_record(queued),
        serialize_job_record(succeeded),
        polls_before_terminal};
}

// Checks that delays is a bounded backoff for the given bounds: one delay for
// each non-terminal poll, the first delay is initial, no delay is less than
// the delay before it, no delay is more than cap, and the last delay is cap.
// The caller must give enough polls for the backoff to reach cap.
void
check_backoff(
    std::vector<std::chrono::milliseconds> const& delays,
    poll_cadence const& cadence,
    std::size_t polls_before_terminal)
{
    REQUIRE(delays.size() == polls_before_terminal);
    REQUIRE(delays.front() == cadence.initial);
    for (std::size_t i = 1; i < delays.size(); ++i)
    {
        REQUIRE(delays[i] >= delays[i - 1]);
    }
    for (auto const& delay : delays)
    {
        REQUIRE(delay <= cadence.cap);
    }
    REQUIRE(delays.back() == cadence.cap);
}

} // namespace

TEST_CASE("resolve_leaf_on_pool short-circuits on an AC hit", tag)
{
    // The pool's AC already associates the key with a digest whose content is
    // in the CAS. resolve_leaf_on_pool must return that content without ever
    // submitting a job.
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};

    blob const content = make_blob("cached-result");
    digest const d = cppcoro::sync_wait(put_content(*cas, content));
    request_key const key = "leaf/ac-hit";
    cppcoro::sync_wait(ac->put(key, d));

    blob const result = cppcoro::sync_wait(resolve_leaf_on_pool(
        ctx, pool, "provider", key, "", std::vector<blob>{}, 0));

    REQUIRE(to_string(result) == "cached-result");
    REQUIRE(pool.submit_count == 0);
}

TEST_CASE(
    "resolve_leaf_on_pool classifies inputs, submits, and returns on success",
    tag)
{
    // No AC hit and an above-boundary input: the input's content must be
    // placed in the pool CAS (digest classification), submit must be called
    // once, and the succeeded result content must be returned.
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};

    blob const result = make_blob("computed-result");
    digest const result_digest = cppcoro::sync_wait(put_content(*cas, result));
    pool.record_to_write.status = job_status::succeeded;
    pool.record_to_write.output_digest = result_digest;

    blob const big_input = make_blob("an input above the size boundary");
    std::size_t const boundary = 4;

    blob const returned = cppcoro::sync_wait(resolve_leaf_on_pool(
        ctx,
        pool,
        "provider",
        "leaf/submit",
        "",
        std::vector<blob>{big_input},
        boundary));

    // Digest classification placed the input's content in the pool CAS.
    REQUIRE(cppcoro::sync_wait(cas->exists(digest_of(big_input))));
    REQUIRE(pool.submit_count == 1);
    REQUIRE(to_string(returned) == "computed-result");
}

TEST_CASE("resolve_leaf_on_pool returns the succeeded result by digest", tag)
{
    // A succeeded record names the result by output_digest; the exact CAS
    // content for that digest must be returned.
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};

    blob const result = make_blob("by-digest-result");
    digest const result_digest = cppcoro::sync_wait(put_content(*cas, result));
    pool.record_to_write.status = job_status::succeeded;
    pool.record_to_write.output_digest = result_digest;

    blob const returned = cppcoro::sync_wait(resolve_leaf_on_pool(
        ctx,
        pool,
        "provider",
        "leaf/by-digest",
        "",
        std::vector<blob>{make_blob("in")},
        1024));

    REQUIRE(to_string(returned) == "by-digest-result");
}

TEST_CASE("resolve_leaf_on_pool surfaces a failed job's error", tag)
{
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};

    pool.record_to_write.status = job_status::failed;
    pool.record_to_write.error = "provider raised an error";

    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(resolve_leaf_on_pool(
            ctx,
            pool,
            "provider",
            "leaf/failed",
            "",
            std::vector<blob>{},
            1024)),
        async_error);
}

TEST_CASE("resolve_leaf_on_pool surfaces a cancelled job", tag)
{
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};

    pool.record_to_write.status = job_status::cancelled;

    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(resolve_leaf_on_pool(
            ctx,
            pool,
            "provider",
            "leaf/cancelled",
            "",
            std::vector<blob>{},
            1024)),
        async_cancelled);
}

TEST_CASE("observe_until_terminal polls until a terminal record appears", tag)
{
    // The record is non-terminal on the first polls and only terminal after
    // several reads. observe_until_terminal must keep polling (exercising
    // schedule_after) and then return the terminal record.
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    job_id const id{"job-backoff"};

    job_record queued;
    queued.id = id;
    queued.key = "leaf/backoff";
    queued.pool_name = "local";
    queued.status = job_status::queued;

    job_record succeeded{queued};
    succeeded.status = job_status::succeeded;
    succeeded.output_digest = "digest-of-result";

    int const polls_before_terminal = 3;
    polling_mutable_store store{
        "polling_store",
        job_record_key(id),
        serialize_job_record(queued),
        serialize_job_record(succeeded),
        polls_before_terminal};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    test_pool pool{"local", *cas, *ac, store};

    job_record const record
        = cppcoro::sync_wait(observe_until_terminal(ctx, pool, id));

    REQUIRE(is_terminal(record.status));
    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(record.output_digest == "digest-of-result");
    // The loop iterated past the non-terminal polls before terminating.
    REQUIRE(store.get_count() == polls_before_terminal);
}

TEST_CASE("observe_until_terminal uses the explicit poll cadence", tag)
{
    // The cadence argument sets the first delay and the cap of the backoff.
    // The bounds are different from the defaults, thus a loop that ignores
    // the argument fails this test.
    auto resources = make_cadence_resources(std::nullopt, std::nullopt);
    delay_recording_context ctx{*resources};

    job_id const id{"job-explicit-cadence"};
    int const polls_before_terminal = 5;
    auto store = make_backoff_store(id, "digest-x", polls_before_terminal);
    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    test_pool pool{"local", *cas, *ac, store};

    poll_cadence const cadence{
        std::chrono::milliseconds{7}, std::chrono::milliseconds{20}};
    job_record const record
        = cppcoro::sync_wait(observe_until_terminal(ctx, pool, id, cadence));

    REQUIRE(record.status == job_status::succeeded);
    REQUIRE(record.output_digest == "digest-x");
    check_backoff(ctx.delays, cadence, polls_before_terminal);
}

TEST_CASE("observe_until_terminal reads the poll cadence from config", tag)
{
    // The overload without a cadence argument reads the pool/poll_* keys
    // from the service config of the context resources.
    auto resources = make_cadence_resources(5, 9);
    delay_recording_context ctx{*resources};

    job_id const id{"job-config-cadence"};
    int const polls_before_terminal = 4;
    auto store = make_backoff_store(id, "digest-y", polls_before_terminal);
    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    test_pool pool{"local", *cas, *ac, store};

    job_record const record
        = cppcoro::sync_wait(observe_until_terminal(ctx, pool, id));

    REQUIRE(record.status == job_status::succeeded);
    poll_cadence const expected{
        std::chrono::milliseconds{5}, std::chrono::milliseconds{9}};
    check_backoff(ctx.delays, expected, polls_before_terminal);
}

TEST_CASE(
    "observe_until_terminal keeps the M2 poll bounds when keys are absent",
    tag)
{
    // With no pool/poll_* keys, the first delay is 1 ms and the backoff
    // stops at 100 ms. Twelve polls are sufficient to reach the cap.
    auto resources = make_cadence_resources(std::nullopt, std::nullopt);
    delay_recording_context ctx{*resources};

    job_id const id{"job-default-cadence"};
    int const polls_before_terminal = 12;
    auto store = make_backoff_store(id, "digest-z", polls_before_terminal);
    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    test_pool pool{"local", *cas, *ac, store};

    job_record const record
        = cppcoro::sync_wait(observe_until_terminal(ctx, pool, id));

    REQUIRE(record.status == job_status::succeeded);
    poll_cadence const expected{
        std::chrono::milliseconds{1}, std::chrono::milliseconds{100}};
    check_backoff(ctx.delays, expected, polls_before_terminal);
}

TEST_CASE("observe_until_terminal rejects an invalid configured cadence", tag)
{
    // A cap that is less than the first delay is not valid. The overload
    // that reads the config throws config_error at the call, before a poll.
    auto resources = make_cadence_resources(50, 10);
    delay_recording_context ctx{*resources};

    job_id const id{"job-invalid-cadence"};
    auto store = make_backoff_store(id, "digest-w", 1);
    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    test_pool pool{"local", *cas, *ac, store};

    REQUIRE_THROWS_AS(observe_until_terminal(ctx, pool, id), config_error);
    REQUIRE(store.get_count() == 0);
    REQUIRE(ctx.delays.empty());
}

TEST_CASE("resolve_leaf_on_pool observes with the configured cadence", tag)
{
    // The job branch reads the cadence from the service config, submits the
    // job, and observes the record with the configured bounds.
    auto resources = make_cadence_resources(3, 4);
    delay_recording_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    blob const result = make_blob("cadence-result");
    digest const result_digest = cppcoro::sync_wait(put_content(*cas, result));

    // test_pool::submit gives the id "job-1". The polling store ignores the
    // put of submit, and supplies the record sequence for that id.
    int const polls_before_terminal = 3;
    auto store = make_backoff_store(
        job_id{"job-1"}, result_digest, polls_before_terminal);
    test_pool pool{"local", *cas, *ac, store};

    blob const returned = cppcoro::sync_wait(resolve_leaf_on_pool(
        ctx,
        pool,
        "provider",
        "leaf/cadence",
        "",
        std::vector<blob>{make_blob("in")},
        1024));

    REQUIRE(to_string(returned) == "cadence-result");
    REQUIRE(pool.submit_count == 1);
    poll_cadence const expected{
        std::chrono::milliseconds{3}, std::chrono::milliseconds{4}};
    check_backoff(ctx.delays, expected, polls_before_terminal);
}

TEST_CASE(
    "resolve_leaf_on_pool rejects an invalid cadence before it submits", tag)
{
    // A zero first delay is not valid. The job branch reads the cadence
    // before it submits, thus no job starts.
    auto resources = make_cadence_resources(0, std::nullopt);
    delay_recording_context ctx{*resources};

    auto cas = make_memory_cas("pool_cas");
    auto ac = make_memory_ac("pool_ac");
    auto store = make_memory_mutable_store("pool_store");
    test_pool pool{"local", *cas, *ac, *store};
    pool.record_to_write.status = job_status::succeeded;

    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(resolve_leaf_on_pool(
            ctx,
            pool,
            "provider",
            "leaf/invalid-cadence",
            "",
            std::vector<blob>{},
            1024)),
        config_error);
    REQUIRE(pool.submit_count == 0);
}

TEST_CASE("a request naming no pool resolves inline", tag)
{
    // The no-pool path is unchanged: a plain request resolves to its value
    // without entering the job branch. Full end-to-end pool selection is
    // covered elsewhere.
    auto resources = make_inner_test_resources();
    non_caching_request_resolution_context ctx{*resources};

    auto req = rq_value(42);
    auto const value = cppcoro::sync_wait(resolve_request(ctx, req));

    REQUIRE(value == 42);
}
