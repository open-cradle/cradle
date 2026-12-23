#include <cradle/plugins/pool/aws/tracked_job_store.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/storage/memory_mutable_store.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "fault_injecting_mutable_store.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][tracked_job_store]";

std::string const pool{"store_pool"};

// Makes a persisted entry of job id. The request key is "leaf/" followed by
// id, unless key has a value.
persisted_entry
make_entry(
    job_id const& id,
    job_status status = job_status::queued,
    std::uint64_t version = 1,
    std::optional<request_key> key = std::nullopt)
{
    persisted_entry entry;
    entry.applied.record.id = id;
    entry.applied.record.key = key.value_or("leaf/" + id);
    entry.applied.record.pool_name = pool;
    entry.applied.record.status = status;
    entry.applied.version = version;
    entry.key = entry.applied.record.key;
    if (status == job_status::failed)
    {
        entry.applied.record.error = "provider error of " + id;
        entry.applied.failure_kind = job_failure_kind::provider_error;
    }
    return entry;
}

// Returns the ids of a list of tracked jobs, in list order.
std::vector<job_id>
ids_of(std::vector<tracked_job> const& list)
{
    std::vector<job_id> ids;
    for (auto const& job : list)
    {
        ids.push_back(job.id);
    }
    return ids;
}

// Returns the ids of the intact entries of a load, in list order.
std::vector<job_id>
ids_of(std::vector<persisted_entry> const& entries)
{
    std::vector<job_id> ids;
    for (auto const& entry : entries)
    {
        ids.push_back(entry.applied.record.id);
    }
    return ids;
}

std::string
bytes_to_string(mutable_value const& value)
{
    return std::string{
        reinterpret_cast<char const*>(value.data()), value.size()};
}

// A tracked_job_store on a fault injector, on a memory store. The memory
// store is the durable state. A restart makes a new tracked_job_store on
// the same memory store.
struct store_fixture
{
    memory_mutable_store_impl durable{"durable"};
    fault_injecting_mutable_store faults{"faults", durable};
    tracked_job_store store{faults, pool};

    void
    add(persisted_entry entry)
    {
        cppcoro::sync_wait(store.add(std::move(entry)));
    }

    // Loads the durable state through a new store, as after a restart.
    loaded_state
    reload()
    {
        tracked_job_store fresh{durable, pool};
        return cppcoro::sync_wait(fresh.load());
    }

    mutable_value
    raw(std::string const& key)
    {
        auto value{cppcoro::sync_wait(durable.get(key))};
        REQUIRE(value.has_value());
        return *value;
    }

    void
    put_raw(std::string const& key, mutable_value value)
    {
        cppcoro::sync_wait(durable.put(key, std::move(value)));
    }

    void
    put_raw(std::string const& key, std::string const& bytes)
    {
        put_raw(key, make_blob(bytes));
    }
};

std::string const entry_a{tracked_job_entry_key(pool, "job-a")};
std::string const index_a{tracked_job_index_key(pool, 0)};
std::string const index_b{tracked_job_index_key(pool, 1)};
std::string const channel{tracked_job_channel_key(pool)};

} // namespace

TEST_CASE("tracked_job_store: the key helpers give the documented layout", tag)
{
    REQUIRE(entry_a == "aws_mirror/store_pool/entry/job-a");
    REQUIRE(index_a == "aws_mirror/store_pool/index/A");
    REQUIRE(index_b == "aws_mirror/store_pool/index/B");
    REQUIRE(channel == "aws_mirror/store_pool/channel");
    REQUIRE_THROWS_AS(tracked_job_index_key(pool, 2), std::invalid_argument);
    REQUIRE_THROWS_AS(tracked_job_index_key(pool, -1), std::invalid_argument);
}

TEST_CASE("tracked_job_store: add writes the entry before the index", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));

    REQUIRE(f.faults.put_keys() == std::vector<std::string>{entry_a, index_a});
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-a"});
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a"});
    REQUIRE(state.unreadable.empty());
    REQUIRE(state.entries[0].key == "leaf/job-a");
    REQUIRE(state.entries[0].applied.record.status == job_status::queued);

    // A second add of the same job puts the entry again, but does not write
    // the index again.
    f.add(make_entry("job-a", job_status::running, 2));
    REQUIRE(f.faults.put_count(entry_a) == 2);
    REQUIRE(f.faults.put_count(index_a) == 1);
    REQUIRE(f.faults.put_count(index_b) == 0);
}

TEST_CASE(
    "tracked_job_store: a dropped index put leaves the job unlisted", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    f.faults.drop_next_put("aws_mirror/store_pool/index/*");
    f.add(make_entry("job-b"));
    REQUIRE(f.faults.pending_faults() == 0);

    // The entry of job-b landed, but no index lists it. Thus, job-b is not
    // tracked after a restart, and it is not unreadable.
    REQUIRE(cppcoro::sync_wait(
        f.durable.exists(tracked_job_entry_key(pool, "job-b"))));
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a"});
    REQUIRE(state.unreadable.empty());
}

TEST_CASE(
    "tracked_job_store: a listed job with no intact entry is unreadable", tag)
{
    store_fixture f;
    f.add(make_entry("job-b"));

    SECTION("the entry put did not land")
    {
        f.faults.drop_next_put(entry_a);
        f.add(make_entry("job-a"));
        REQUIRE_FALSE(cppcoro::sync_wait(f.durable.exists(entry_a)));
    }
    SECTION("the entry put is torn")
    {
        f.add(make_entry("job-a"));
        f.faults.tear_next_put(entry_a);
        cppcoro::sync_wait(
            f.store.update(make_entry("job-a", job_status::running, 2)));
    }
    SECTION("the check value does not agree with the payload")
    {
        f.add(make_entry("job-a"));
        auto bytes{bytes_to_string(f.raw(entry_a))};
        bytes.back() = static_cast<char>(bytes.back() ^ 0x01);
        f.put_raw(entry_a, bytes);
    }
    SECTION("the entry is the entry of a different job")
    {
        f.add(make_entry("job-a"));
        f.put_raw(entry_a, f.raw(tracked_job_entry_key(pool, "job-b")));
    }
    SECTION("the entry has a different request key")
    {
        f.add(make_entry("job-a"));
        memory_mutable_store_impl scratch{"scratch"};
        tracked_job_store other{scratch, pool};
        cppcoro::sync_wait(
            other.add(make_entry("job-a", job_status::running, 2, "leaf/x")));
        auto const bytes{cppcoro::sync_wait(scratch.get(entry_a))};
        REQUIRE(bytes.has_value());
        f.put_raw(entry_a, *bytes);
    }

    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-b"});
    REQUIRE(ids_of(state.unreadable) == std::vector<job_id>{"job-a"});
    REQUIRE(state.unreadable[0].key == "leaf/job-a");

    // The unreadable job stays in the list for the next index write.
    memory_mutable_store_impl& durable{f.durable};
    tracked_job_store restarted{durable, pool};
    cppcoro::sync_wait(restarted.load());
    cppcoro::sync_wait(restarted.add(make_entry("job-c")));
    REQUIRE(
        ids_of(restarted.tracked())
        == std::vector<job_id>{"job-b", "job-a", "job-c"});
    auto const again{f.reload()};
    REQUIRE(ids_of(again.unreadable) == std::vector<job_id>{"job-a"});
}

TEST_CASE(
    "tracked_job_store: the intact slot with the higher sequence wins", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    f.add(make_entry("job-b"));
    f.add(make_entry("job-c"));
    // The writes alternate between the slots.
    REQUIRE(
        f.faults.put_keys()
        == std::vector<std::string>{
            entry_a,
            index_a,
            tracked_job_entry_key(pool, "job-b"),
            index_b,
            tracked_job_entry_key(pool, "job-c"),
            index_a});
    std::vector<job_id> const all{"job-a", "job-b", "job-c"};
    REQUIRE(ids_of(f.reload().entries) == all);

    // Swap the two slots. The winner is the slot with the higher sequence
    // number, not a fixed slot.
    auto const a_bytes{f.raw(index_a)};
    auto const b_bytes{f.raw(index_b)};
    f.put_raw(index_a, b_bytes);
    f.put_raw(index_b, a_bytes);
    REQUIRE(ids_of(f.reload().entries) == all);

    // The next write of a restarted store goes to the slot that does not
    // hold the winner, with a higher sequence number.
    fault_injecting_mutable_store counter{"counter", f.durable};
    tracked_job_store restarted{counter, pool};
    cppcoro::sync_wait(restarted.load());
    cppcoro::sync_wait(restarted.remove("job-b"));
    REQUIRE(counter.put_keys() == std::vector<std::string>{index_a});
    REQUIRE(
        ids_of(f.reload().entries) == std::vector<job_id>{"job-a", "job-c"});
}

TEST_CASE("tracked_job_store: a torn target slot keeps the old list", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    f.faults.tear_next_put(index_b);
    f.add(make_entry("job-b"));
    REQUIRE(f.faults.pending_faults() == 0);

    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a"});
    REQUIRE(state.unreadable.empty());

    // After a restart, the next write goes to the torn slot again, and the
    // intact slot stays.
    fault_injecting_mutable_store counter{"counter", f.durable};
    tracked_job_store restarted{counter, pool};
    cppcoro::sync_wait(restarted.load());
    cppcoro::sync_wait(restarted.add(make_entry("job-c")));
    REQUIRE(counter.put_count(index_b) == 1);
    REQUIRE(counter.put_count(index_a) == 0);
    REQUIRE(
        ids_of(f.reload().entries) == std::vector<job_id>{"job-a", "job-c"});
}

TEST_CASE("tracked_job_store: a torn other slot changes nothing", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    f.add(make_entry("job-b"));
    // Slot B holds the latest list. Tear slot A, which holds the older list.
    auto const bytes{bytes_to_string(f.raw(index_a))};
    f.put_raw(index_a, bytes.substr(0, bytes.size() / 2));

    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a", "job-b"});
    REQUIRE(state.unreadable.empty());
}

TEST_CASE("tracked_job_store: no torn value loads as a value", tag)
{
    store_fixture f;
    auto record{make_entry("job-a", job_status::running, 7)};
    record.applied.attempt = 2;
    record.applied.wait_reason = "retry";
    f.add(record);
    f.add(make_entry("job-b"));
    std::chrono::system_clock::time_point const at{
        std::chrono::milliseconds{1'700'000'000'123}};
    cppcoro::sync_wait(f.store.record_confirmation("gen-7", at));

    SECTION("an entry")
    {
        auto const full{bytes_to_string(f.raw(entry_a))};
        for (std::size_t keep = 0; keep < full.size(); ++keep)
        {
            INFO("keep " << keep << " of " << full.size());
            f.put_raw(entry_a, full.substr(0, keep));
            auto const state{f.reload()};
            REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-b"});
            REQUIRE(ids_of(state.unreadable) == std::vector<job_id>{"job-a"});
        }
    }
    SECTION("the slot of the latest index")
    {
        auto const full{bytes_to_string(f.raw(index_b))};
        for (std::size_t keep = 0; keep < full.size(); ++keep)
        {
            INFO("keep " << keep << " of " << full.size());
            f.put_raw(index_b, full.substr(0, keep));
            auto const state{f.reload()};
            // The older slot wins. It lists only job-a.
            REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a"});
            REQUIRE(state.unreadable.empty());
        }
    }
    SECTION("the channel state")
    {
        auto const full{bytes_to_string(f.raw(channel))};
        for (std::size_t keep = 0; keep < full.size(); ++keep)
        {
            INFO("keep " << keep << " of " << full.size());
            f.put_raw(channel, full.substr(0, keep));
            auto const state{f.reload()};
            REQUIRE_FALSE(state.channel_generation.has_value());
            REQUIRE_FALSE(state.last_confirmed.has_value());
            REQUIRE(state.entries.size() == 2);
        }
    }
}

TEST_CASE("tracked_job_store: a failed put leaves the list unchanged", tag)
{
    auto const also_land = GENERATE(false, true);
    INFO("also_land " << also_land);
    store_fixture f;
    f.add(make_entry("job-a"));

    SECTION("the index put fails")
    {
        f.faults.fail_next_put(index_b, also_land);
        REQUIRE_THROWS_AS(f.add(make_entry("job-b")), injected_put_error);
        REQUIRE(f.faults.put_count(index_b) == 1);
        if (!also_land)
        {
            REQUIRE(
                ids_of(f.reload().entries) == std::vector<job_id>{"job-a"});
        }
    }
    SECTION("the entry put fails")
    {
        f.faults.fail_next_put(
            tracked_job_entry_key(pool, "job-b"), also_land);
        REQUIRE_THROWS_AS(f.add(make_entry("job-b")), injected_put_error);
        // The add stopped before the index write.
        REQUIRE(f.faults.put_count(index_b) == 0);
        REQUIRE(ids_of(f.reload().entries) == std::vector<job_id>{"job-a"});
    }
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-a"});

    // The next index write replaces a list that a failed put stored.
    f.add(make_entry("job-c"));
    REQUIRE(
        ids_of(f.store.tracked()) == std::vector<job_id>{"job-a", "job-c"});
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a", "job-c"});
    REQUIRE(state.unreadable.empty());
}

TEST_CASE("tracked_job_store: update writes only a listed job", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    auto const puts{f.faults.put_count()};

    cppcoro::sync_wait(
        f.store.update(make_entry("job-x", job_status::running, 2)));
    REQUIRE(f.faults.put_count() == puts);
    REQUIRE_FALSE(cppcoro::sync_wait(
        f.durable.exists(tracked_job_entry_key(pool, "job-x"))));

    cppcoro::sync_wait(
        f.store.update(make_entry("job-a", job_status::succeeded, 3)));
    REQUIRE(f.faults.put_keys().back() == entry_a);
    auto const state{f.reload()};
    REQUIRE(state.entries.size() == 1);
    REQUIRE(state.entries[0].applied.record.status == job_status::succeeded);
    REQUIRE(state.entries[0].applied.version == 3);
}

TEST_CASE("tracked_job_store: remove takes the job out of the index only", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    f.add(make_entry("job-b"));
    auto const puts{f.faults.put_count()};

    cppcoro::sync_wait(f.store.remove("job-unknown"));
    REQUIRE(f.faults.put_count() == puts);

    cppcoro::sync_wait(f.store.remove("job-a"));
    REQUIRE(f.faults.put_keys().back() == index_a);
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-b"});
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-b"});
    REQUIRE(state.unreadable.empty());
    // The entry value stays as harmless garbage.
    REQUIRE(cppcoro::sync_wait(f.durable.exists(entry_a)));

    // A remove that fails does not change the list.
    f.faults.fail_next_put(index_b, false);
    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(f.store.remove("job-b")), injected_put_error);
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-b"});
}

// The index put of remove throws after it landed. Thus, the durable index
// does not list job-a, but the memory list still holds job-a. The next add
// of job-a must write the index again. If it does not, the add is lost.
TEST_CASE(
    "tracked_job_store: add after a landed failed remove lists the job", tag)
{
    store_fixture f;
    f.add(make_entry("job-a"));
    REQUIRE(ids_of(f.reload().entries) == std::vector<job_id>{"job-a"});

    f.faults.fail_next_put(index_b, true);
    REQUIRE_THROWS_AS(
        cppcoro::sync_wait(f.store.remove("job-a")), injected_put_error);
    REQUIRE(f.faults.pending_faults() == 0);
    // The put landed: the durable index does not list job-a. The memory
    // list did not change.
    REQUIRE(f.reload().entries.empty());
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-a"});

    auto const index_puts{
        f.faults.put_count(index_a) + f.faults.put_count(index_b)};
    f.add(make_entry("job-a", job_status::running, 2));
    REQUIRE(
        f.faults.put_count(index_a) + f.faults.put_count(index_b)
        == index_puts + 1);
    REQUIRE(ids_of(f.store.tracked()) == std::vector<job_id>{"job-a"});
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == std::vector<job_id>{"job-a"});
    REQUIRE(state.unreadable.empty());
    REQUIRE(state.entries[0].applied.record.status == job_status::running);
    REQUIRE(state.entries[0].applied.version == 2);
}

// The index put of add throws after it landed. Thus, the durable index
// lists job-b, but the memory list does not hold job-b. The next remove of
// job-b must write the index again. If it does not, job-b stays listed.
TEST_CASE(
    "tracked_job_store: remove after a landed failed add unlists the job", tag)
{
    auto const first_job = GENERATE(false, true);
    INFO("first_job " << first_job);
    store_fixture f;
    std::vector<job_id> expected;
    std::string failing_slot{index_a};
    if (first_job)
    {
        f.add(make_entry("job-a"));
        expected.push_back("job-a");
        failing_slot = index_b;
    }

    f.faults.fail_next_put(failing_slot, true);
    REQUIRE_THROWS_AS(f.add(make_entry("job-b")), injected_put_error);
    REQUIRE(f.faults.pending_faults() == 0);
    // The put landed: the durable index lists job-b. The memory list did
    // not change.
    auto with_b{expected};
    with_b.push_back("job-b");
    REQUIRE(ids_of(f.reload().entries) == with_b);
    REQUIRE(ids_of(f.store.tracked()) == expected);

    cppcoro::sync_wait(f.store.remove("job-b"));
    REQUIRE(ids_of(f.store.tracked()) == expected);
    auto const state{f.reload()};
    REQUIRE(ids_of(state.entries) == expected);
    REQUIRE(state.unreadable.empty());

    // The index is known again. Thus, a remove of a job that is not listed
    // does not write the index.
    auto const puts{f.faults.put_count()};
    cppcoro::sync_wait(f.store.remove("job-b"));
    REQUIRE(f.faults.put_count() == puts);
}

TEST_CASE("tracked_job_store: record_confirmation persists the channel", tag)
{
    store_fixture f;
    REQUIRE_FALSE(f.reload().channel_generation.has_value());

    std::chrono::system_clock::time_point const first{
        std::chrono::milliseconds{1'000}};
    std::chrono::system_clock::time_point const second{
        std::chrono::milliseconds{1'700'000'000'456}};
    cppcoro::sync_wait(f.store.record_confirmation("gen-1", first));
    auto state{f.reload()};
    REQUIRE(state.channel_generation == std::optional<std::string>{"gen-1"});
    REQUIRE(state.last_confirmed == first);

    cppcoro::sync_wait(f.store.record_confirmation("gen-2", second));
    state = f.reload();
    REQUIRE(state.channel_generation == std::optional<std::string>{"gen-2"});
    REQUIRE(state.last_confirmed == second);

    // A torn write gives no channel state. It does not give the old value
    // or a part of the new value.
    f.faults.tear_next_put(channel);
    cppcoro::sync_wait(f.store.record_confirmation("gen-3", first));
    state = f.reload();
    REQUIRE_FALSE(state.channel_generation.has_value());
    REQUIRE_FALSE(state.last_confirmed.has_value());
}

TEST_CASE("tracked_job_store: a restart on the same store gives the jobs", tag)
{
    memory_mutable_store_impl durable{"durable"};
    auto failed{make_entry("job-f", job_status::failed, 5)};
    failed.applied.attempt = 3;
    auto requeued{make_entry("job-q", job_status::queued, 4)};
    requeued.applied.attempt = 2;
    requeued.applied.wait_reason = "retry";
    auto detached{make_entry("job-d", job_status::running, 2)};
    detached.detached = true;
    std::uint64_t const high_version{0xffff'ffff'0000};
    auto large{make_entry("job-l", job_status::running, high_version)};
    {
        tracked_job_store first{durable, pool};
        cppcoro::sync_wait(first.add(failed));
        cppcoro::sync_wait(first.add(requeued));
        cppcoro::sync_wait(first.add(detached));
        cppcoro::sync_wait(first.add(large));
    }

    tracked_job_store second{durable, pool};
    REQUIRE(second.tracked().empty());
    auto const state{cppcoro::sync_wait(second.load())};
    std::vector<job_id> const ids{"job-f", "job-q", "job-d", "job-l"};
    REQUIRE(ids_of(state.entries) == ids);
    REQUIRE(ids_of(second.tracked()) == ids);
    REQUIRE(state.unreadable.empty());

    auto const& f{state.entries[0]};
    REQUIRE(f.applied.record.status == job_status::failed);
    REQUIRE(f.applied.record.error == "provider error of job-f");
    REQUIRE(f.applied.failure_kind == job_failure_kind::provider_error);
    REQUIRE(f.applied.version == 5);
    REQUIRE(f.applied.attempt == 3);
    REQUIRE_FALSE(f.detached);
    auto const& q{state.entries[1]};
    REQUIRE(q.applied.attempt == 2);
    REQUIRE(q.applied.wait_reason == std::optional<std::string>{"retry"});
    REQUIRE(state.entries[2].detached);
    REQUIRE(state.entries[3].applied.version == high_version);

    // The values of one pool are not visible to a different pool.
    tracked_job_store other{durable, "other_pool"};
    auto const other_state{cppcoro::sync_wait(other.load())};
    REQUIRE(other_state.entries.empty());
    REQUIRE(other_state.unreadable.empty());
}
