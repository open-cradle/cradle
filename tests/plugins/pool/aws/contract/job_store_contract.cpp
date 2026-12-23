#include "job_store_contract.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

namespace {

char const contract_tags[] = "[plugins][pool][aws][contract]";

// A Catch2 test invoker that runs a function object. Catch2 owns the
// invoker after the registration.
class function_invoker : public Catch::ITestInvoker
{
 public:
    explicit function_invoker(std::function<void()> body)
        : body_{std::move(body)}
    {
    }

    void
    invoke() const override
    {
        body_();
    }

 private:
    std::function<void()> body_;
};

// Registers body as a Catch2 test case with the given name. Catch2 copies
// the name and the tags.
void
register_case(
    std::string const& name,
    std::string const& prefix,
    std::function<void()> body)
{
    std::string const tags{fmt::format("{}[{}]", contract_tags, prefix)};
    Catch::AutoReg const registration{
        new function_invoker{std::move(body)},
        Catch::SourceLineInfo{__FILE__, static_cast<std::size_t>(__LINE__)},
        Catch::StringRef{},
        Catch::NameAndTags{
            Catch::StringRef{name.c_str(), name.size()},
            Catch::StringRef{tags.c_str(), tags.size()}}};
}

// Returns a text that is unique in this process and very probably unique
// across processes. A case on a shared AWS resource must not see the items
// of an earlier run.
std::string
make_unique_text(std::string const& what)
{
    static std::atomic<std::size_t> counter{0};
    static std::string const run_id{[] {
        std::random_device device;
        return fmt::format("{:08x}{:08x}", device(), device());
    }()};
    return fmt::format("contract-{}-{}-{}", what, run_id, ++counter);
}

// Makes the first record of a new run: queued, version 1, attempt 1.
versioned_job_record
make_initial(job_id const& id, request_key const& key)
{
    versioned_job_record initial;
    initial.record.id = id;
    initial.record.key = key;
    initial.record.pool_name = "contract_pool";
    initial.record.status = job_status::queued;
    initial.version = 1;
    initial.attempt = 1;
    return initial;
}

// Makes a new run for a new key and a new id. Returns the id.
job_id
make_run(authoritative_job_store_intf& store, std::string const& client)
{
    job_id const id{make_unique_text("id")};
    request_key const key{make_unique_text("key")};
    auto const result{cppcoro::sync_wait(
        store.create_run(key, make_initial(id, key), client))};
    REQUIRE(result.outcome == create_run_outcome::created);
    REQUIRE(result.id == id);
    return id;
}

// Case 1: concurrent create_run calls for one key give exactly one created.
// All other calls give exists with the same id.
void
run_case_1(job_store_factory const& make_store)
{
    auto store{make_store()};
    request_key const key{make_unique_text("key")};
    std::size_t const callers{8};

    // Each caller has its own id and its own client. All callers start at
    // the same time.
    std::promise<void> go;
    std::shared_future<void> const gate{go.get_future().share()};
    std::vector<job_id> ids;
    std::vector<std::future<create_run_result>> results;
    for (std::size_t i = 0; i != callers; ++i)
    {
        ids.push_back(make_unique_text("id"));
    }
    for (std::size_t i = 0; i != callers; ++i)
    {
        results.push_back(
            std::async(std::launch::async, [&store, &key, &ids, gate, i] {
                gate.wait();
                return cppcoro::sync_wait(store->create_run(
                    key,
                    make_initial(ids[i], key),
                    fmt::format("client_{}", i)));
            }));
    }
    go.set_value();

    std::size_t created{0};
    std::optional<job_id> winner;
    std::vector<create_run_result> outcomes;
    for (auto& result : results)
    {
        outcomes.push_back(result.get());
    }
    for (auto const& outcome : outcomes)
    {
        if (outcome.outcome == create_run_outcome::created)
        {
            ++created;
            winner = outcome.id;
        }
    }
    REQUIRE(created == 1);
    REQUIRE(winner.has_value());
    for (auto const& outcome : outcomes)
    {
        REQUIRE(outcome.id == *winner);
        REQUIRE(outcome.entry.id == *winner);
    }

    // Only the record of the winner exists.
    for (auto const& id : ids)
    {
        auto const record{cppcoro::sync_wait(store->get_record(id))};
        REQUIRE(record.has_value() == (id == *winner));
    }
    auto const record{cppcoro::sync_wait(store->get_record(*winner))};
    REQUIRE(record.has_value());
    REQUIRE(record->version == 1);
    REQUIRE(record->record.status == job_status::queued);
}

// Case 2: create_run writes the entry, the record (version 1, attempt 1,
// queued), and the tracker entry together.
void
run_case_2(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const client{"client_a"};
    std::string const other_client{"client_b"};

    // The record and the tracker entry of a new run.
    job_id const id{make_unique_text("id")};
    request_key const key{make_unique_text("key")};
    auto const created{cppcoro::sync_wait(
        store->create_run(key, make_initial(id, key), client))};
    REQUIRE(created.outcome == create_run_outcome::created);
    REQUIRE(created.id == id);
    REQUIRE(created.entry.id == id);
    REQUIRE(created.entry.state == inflight_entry_state::open);

    auto const record{cppcoro::sync_wait(store->get_record(id))};
    REQUIRE(record.has_value());
    REQUIRE(record->record.id == id);
    REQUIRE(record->record.key == key);
    REQUIRE(record->record.status == job_status::queued);
    REQUIRE(record->version == 1);
    REQUIRE(record->attempt == 1);
    REQUIRE_FALSE(record->wait_reason.has_value());

    // Only the creating client has a tracker entry. The detach of the last
    // tracker entry of a live run writes cancelled at version 2.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, other_client, true))
        == detach_outcome::not_tracked);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, client, true))
        == detach_outcome::last_run_cancelled);
    auto const after{cppcoro::sync_wait(store->get_record(id))};
    REQUIRE(after.has_value());
    REQUIRE(after->record.status == job_status::cancelled);
    REQUIRE(after->version == 2);

    // The entry: a later create_run for the same key gives exists with the
    // first id, and writes no record for its own id.
    job_id const second_id{make_unique_text("id")};
    request_key const second_key{make_unique_text("key")};
    REQUIRE(
        cppcoro::sync_wait(
            store->create_run(
                second_key, make_initial(second_id, second_key), client))
            .outcome
        == create_run_outcome::created);
    job_id const late_id{make_unique_text("id")};
    auto const exists{cppcoro::sync_wait(store->create_run(
        second_key, make_initial(late_id, second_key), other_client))};
    REQUIRE(exists.outcome == create_run_outcome::exists);
    REQUIRE(exists.id == second_id);
    REQUIRE(exists.entry.id == second_id);
    REQUIRE_FALSE(cppcoro::sync_wait(store->get_record(late_id)).has_value());
}

// Case 3: replace_stale_run succeeds only when the entry still names
// stale_id.
void
run_case_3(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const client{"client_a"};
    std::string const other_client{"client_b"};
    job_id const first_id{make_unique_text("id")};
    request_key const key{make_unique_text("key")};
    REQUIRE(
        cppcoro::sync_wait(
            store->create_run(key, make_initial(first_id, key), client))
            .outcome
        == create_run_outcome::created);

    // The entry does not name the given id: no change.
    job_id const wrong_id{make_unique_text("id")};
    job_id const refused_id{make_unique_text("id")};
    REQUIRE_FALSE(cppcoro::sync_wait(store->replace_stale_run(
        key, wrong_id, make_initial(refused_id, key), other_client)));
    REQUIRE_FALSE(
        cppcoro::sync_wait(store->get_record(refused_id)).has_value());
    job_id const probe_id{make_unique_text("id")};
    auto const unchanged{cppcoro::sync_wait(
        store->create_run(key, make_initial(probe_id, key), other_client))};
    REQUIRE(unchanged.outcome == create_run_outcome::exists);
    REQUIRE(unchanged.id == first_id);

    // The entry names the given id: the new run replaces it, as create_run
    // makes a run.
    job_id const second_id{make_unique_text("id")};
    REQUIRE(cppcoro::sync_wait(store->replace_stale_run(
        key, first_id, make_initial(second_id, key), other_client)));
    auto const replaced{cppcoro::sync_wait(
        store->create_run(key, make_initial(probe_id, key), client))};
    REQUIRE(replaced.outcome == create_run_outcome::exists);
    REQUIRE(replaced.id == second_id);
    REQUIRE(replaced.entry.id == second_id);
    REQUIRE(replaced.entry.state == inflight_entry_state::open);
    auto const record{cppcoro::sync_wait(store->get_record(second_id))};
    REQUIRE(record.has_value());
    REQUIRE(record->record.key == key);
    REQUIRE(record->record.status == job_status::queued);
    REQUIRE(record->version == 1);
    REQUIRE(record->attempt == 1);

    // A second replacement of the first id fails, because the entry names
    // the second id now.
    job_id const late_id{make_unique_text("id")};
    REQUIRE_FALSE(cppcoro::sync_wait(store->replace_stale_run(
        key, first_id, make_initial(late_id, key), client)));
    REQUIRE_FALSE(cppcoro::sync_wait(store->get_record(late_id)).has_value());

    // Only the replacing client tracks the new run.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(second_id, client, true))
        == detach_outcome::not_tracked);
    REQUIRE(
        cppcoro::sync_wait(
            store->detach_tracker(second_id, other_client, true))
        == detach_outcome::last_run_cancelled);
}

// Case 4: register_tracker and unregister_tracker are idempotent.
void
run_case_4(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const client{"client_a"};
    std::string const other_client{"client_b"};
    job_id const id{make_run(*store, client)};

    // Two registrations of one client give one tracker entry.
    cppcoro::sync_wait(store->register_tracker(id, other_client));
    cppcoro::sync_wait(store->register_tracker(id, other_client));
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, other_client, true))
        == detach_outcome::others_remain);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, other_client, true))
        == detach_outcome::not_tracked);

    // A registration of a client that tracks the job already adds no
    // entry.
    cppcoro::sync_wait(store->register_tracker(id, client));

    // Two removals of one client do not fail. A removal of a client with
    // no entry does not fail.
    cppcoro::sync_wait(store->register_tracker(id, other_client));
    cppcoro::sync_wait(store->unregister_tracker(id, other_client));
    cppcoro::sync_wait(store->unregister_tracker(id, other_client));
    cppcoro::sync_wait(store->unregister_tracker(id, "client_c"));

    // No registration or removal wrote the record.
    auto const record{cppcoro::sync_wait(store->get_record(id))};
    REQUIRE(record.has_value());
    REQUIRE(record->version == 1);
    REQUIRE(record->record.status == job_status::queued);

    // Only client is a tracker now, with one entry.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, other_client, true))
        == detach_outcome::not_tracked);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, client, true))
        == detach_outcome::last_run_cancelled);
}

// Case 7: get_record after a write returns that write. get_records keeps the
// input order, marks absent records, and handles more than 100 ids.
void
run_case_7(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const client{"client_a"};

    std::vector<job_id> ids;
    for (int i = 0; i != 3; ++i)
    {
        ids.push_back(make_run(*store, client));
    }
    for (auto const& id : ids)
    {
        auto const record{cppcoro::sync_wait(store->get_record(id))};
        REQUIRE(record.has_value());
        REQUIRE(record->record.id == id);
        REQUIRE(record->version == 1);
    }

    // A later write: the cancel of ids[1] at version 2.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(ids[1], client, true))
        == detach_outcome::last_run_cancelled);
    auto const written{cppcoro::sync_wait(store->get_record(ids[1]))};
    REQUIRE(written.has_value());
    REQUIRE(written->version == 2);
    REQUIRE(written->record.status == job_status::cancelled);

    job_id const absent{make_unique_text("absent")};
    REQUIRE_FALSE(cppcoro::sync_wait(store->get_record(absent)).has_value());

    // A small batch keeps the input order and marks the absent record.
    std::vector<job_id> const small{ids[2], absent, ids[0], ids[1]};
    auto const small_items{cppcoro::sync_wait(store->get_records(small))};
    REQUIRE(small_items.size() == small.size());
    for (std::size_t i = 0; i != small.size(); ++i)
    {
        REQUIRE(small_items[i].id == small[i]);
    }
    REQUIRE(small_items[0].record.has_value());
    REQUIRE_FALSE(small_items[1].record.has_value());
    REQUIRE(small_items[2].record.has_value());
    REQUIRE(small_items[3].record.has_value());
    REQUIRE(small_items[3].record->version == 2);

    // A batch of more than 100 ids. The present records are at the start,
    // in the middle, and at the end.
    std::size_t const batch_size{150};
    std::vector<job_id> large;
    for (std::size_t i = 0; i != batch_size; ++i)
    {
        large.push_back(make_unique_text("absent"));
    }
    large[0] = ids[0];
    large[batch_size / 2] = ids[1];
    large[batch_size - 1] = ids[2];
    auto const large_items{cppcoro::sync_wait(store->get_records(large))};
    REQUIRE(large_items.size() == batch_size);
    for (std::size_t i = 0; i != batch_size; ++i)
    {
        INFO("index " << i);
        REQUIRE(large_items[i].id == large[i]);
        bool const present{
            i == 0 || i == batch_size / 2 || i == batch_size - 1};
        REQUIRE(large_items[i].record.has_value() == present);
    }
}

// Case 5: detach_tracker gives each detach_outcome in its case: not
// tracked, others remain, last run cancelled (version + 1), and last run
// terminal (status kept).
void
run_case_5(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const a{"client_a"};
    std::string const b{"client_b"};
    std::string const c{"client_c"};

    auto const require_record
        = [&store](job_id const& id, job_status status, std::uint64_t ver) {
              auto const record{cppcoro::sync_wait(store->get_record(id))};
              REQUIRE(record.has_value());
              REQUIRE(record->record.status == status);
              REQUIRE(record->version == ver);
          };

    // A live run with three trackers.
    job_id const id{make_run(*store, a)};
    cppcoro::sync_wait(store->register_tracker(id, b));
    cppcoro::sync_wait(store->register_tracker(id, c));

    // Not tracked: a client with no tracker entry. Nothing changes.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, "client_x", true))
        == detach_outcome::not_tracked);
    require_record(id, job_status::queued, 1);

    // Others remain: the run continues, with and without cancel_if_last.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, a, true))
        == detach_outcome::others_remain);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, b, false))
        == detach_outcome::others_remain);
    require_record(id, job_status::queued, 1);

    // A second detach of the same client: not tracked.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, a, true))
        == detach_outcome::not_tracked);

    // Last run cancelled: the last tracker entry of a live run goes, and
    // the same step writes cancelled at the next version.
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, c, true))
        == detach_outcome::last_run_cancelled);
    require_record(id, job_status::cancelled, 2);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, c, true))
        == detach_outcome::not_tracked);

    // A terminal record: others remain while a different tracker entry
    // stays, then last run terminal. The terminal status and its version
    // do not change.
    cppcoro::sync_wait(store->register_tracker(id, a));
    cppcoro::sync_wait(store->register_tracker(id, b));
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, a, true))
        == detach_outcome::others_remain);
    require_record(id, job_status::cancelled, 2);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(id, b, true))
        == detach_outcome::last_run_terminal);
    require_record(id, job_status::cancelled, 2);

    // The last tracker entry of a live run, with no cancel: others remain.
    // The run continues with no tracker entry.
    job_id const kept{make_run(*store, a)};
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(kept, a, false))
        == detach_outcome::others_remain);
    require_record(kept, job_status::queued, 1);
    REQUIRE(
        cppcoro::sync_wait(store->detach_tracker(kept, a, true))
        == detach_outcome::not_tracked);
    require_record(kept, job_status::queued, 1);
}

// Case 6: a last detach against a concurrent register_tracker never gives
// a cancelled run with a registered tracker that read a live record (R1).
// Each round starts the detach and the register-then-read at the same
// time. Each order can occur. The case examines the result of each round.
void
run_case_6(job_store_factory const& make_store)
{
    auto store{make_store()};
    std::string const canceller{"client_a"};
    std::string const attacher{"client_b"};
    int const rounds{50};
    int attached_rounds{0};
    int cancelled_rounds{0};
    for (int round = 0; round != rounds; ++round)
    {
        INFO("round " << round);
        job_id const id{make_run(*store, canceller)};

        std::promise<void> go;
        std::shared_future<void> const gate{go.get_future().share()};
        auto detach{std::async(std::launch::async, [&, gate] {
            gate.wait();
            return cppcoro::sync_wait(
                store->detach_tracker(id, canceller, true));
        })};
        auto attach{std::async(std::launch::async, [&, gate] {
            gate.wait();
            cppcoro::sync_wait(store->register_tracker(id, attacher));
            return cppcoro::sync_wait(store->get_record(id));
        })};
        go.set_value();
        auto const outcome{detach.get()};
        auto const read{attach.get()};
        REQUIRE(read.has_value());
        auto const final_record{cppcoro::sync_wait(store->get_record(id))};
        REQUIRE(final_record.has_value());

        if (!is_terminal(read->record.status))
        {
            // The registration came first. The run stays live for the
            // attacher, and the attacher is the only tracker.
            ++attached_rounds;
            REQUIRE(outcome == detach_outcome::others_remain);
            REQUIRE(final_record->record.status == job_status::queued);
            REQUIRE(final_record->version == 1);
            REQUIRE(
                cppcoro::sync_wait(store->detach_tracker(id, attacher, true))
                == detach_outcome::last_run_cancelled);
        }
        else
        {
            // The transaction came first. The attacher reads cancelled,
            // thus it does not join the run.
            ++cancelled_rounds;
            REQUIRE(outcome == detach_outcome::last_run_cancelled);
            REQUIRE(read->record.status == job_status::cancelled);
            REQUIRE(read->version == 2);
            REQUIRE(final_record->record.status == job_status::cancelled);
            REQUIRE(final_record->version == 2);
        }
    }
    REQUIRE(attached_rounds + cancelled_rounds == rounds);
}

// Requires that call throws the error of fault.
template<typename Call>
void
require_fault_error(contract_store_fault fault, Call&& call)
{
    if (fault == contract_store_fault::credentials_expired)
    {
        REQUIRE_THROWS_AS(call(), aws_credentials_expired_error);
    }
    else
    {
        REQUIRE_THROWS_AS(call(), aws_transport_error);
    }
}

// Case 8: each method maps an expired credential and a transport fault to
// aws_credentials_expired_error and aws_transport_error.
void
run_case_8(
    job_store_factory const& make_store,
    job_store_fault_injector const& inject_fault)
{
    for (auto const fault :
         {contract_store_fault::transport,
          contract_store_fault::credentials_expired})
    {
        INFO(
            "fault "
            << (fault == contract_store_fault::transport
                    ? "transport"
                    : "credentials_expired"));
        auto store{make_store()};
        std::string const client{"client_a"};
        job_id const id{make_run(*store, client)};
        auto const held{cppcoro::sync_wait(store->get_record(id))};
        REQUIRE(held.has_value());
        request_key const key{held->record.key};

        inject_fault(*store, fault);
        require_fault_error(fault, [&] {
            job_id const new_id{make_unique_text("id")};
            request_key const new_key{make_unique_text("key")};
            return cppcoro::sync_wait(store->create_run(
                new_key, make_initial(new_id, new_key), client));
        });
        require_fault_error(fault, [&] {
            job_id const new_id{make_unique_text("id")};
            return cppcoro::sync_wait(store->replace_stale_run(
                key, id, make_initial(new_id, key), client));
        });
        require_fault_error(fault, [&] {
            cppcoro::sync_wait(store->register_tracker(id, "client_b"));
            return 0;
        });
        require_fault_error(fault, [&] {
            cppcoro::sync_wait(store->unregister_tracker(id, client));
            return 0;
        });
        require_fault_error(fault, [&] {
            return cppcoro::sync_wait(store->detach_tracker(id, client, true));
        });
        require_fault_error(
            fault, [&] { return cppcoro::sync_wait(store->get_record(id)); });
        require_fault_error(fault, [&] {
            return cppcoro::sync_wait(
                store->get_records(std::vector<job_id>{id}));
        });

        // After the fault, the store works, and the failed calls changed
        // nothing.
        inject_fault(*store, std::nullopt);
        auto const after{cppcoro::sync_wait(store->get_record(id))};
        REQUIRE(after.has_value());
        REQUIRE(after->version == held->version);
        REQUIRE(after->record.status == held->record.status);
    }
}

std::string
make_case_name(std::string const& prefix, std::string const& what)
{
    return fmt::format("job store contract ({}): {}", prefix, what);
}

} // namespace

void
register_job_store_contract_cases(
    std::string const& prefix, job_store_factory make_store)
{
    register_case(
        make_case_name(
            prefix,
            "case 1: concurrent create_run calls give exactly one created"),
        prefix,
        [make_store] { run_case_1(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 2: create_run writes the entry, the record, and the "
            "tracker entry"),
        prefix,
        [make_store] { run_case_2(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 3: replace_stale_run succeeds only on the named run"),
        prefix,
        [make_store] { run_case_3(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 4: register_tracker and unregister_tracker are "
            "idempotent"),
        prefix,
        [make_store] { run_case_4(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 5: detach_tracker gives each detach outcome in its case"),
        prefix,
        [make_store] { run_case_5(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 6: a last detach and a concurrent attach never join a "
            "cancelled run"),
        prefix,
        [make_store] { run_case_6(make_store); });
    register_case(
        make_case_name(
            prefix,
            "case 7: reads return the last write and keep the input order"),
        prefix,
        [make_store] { run_case_7(make_store); });
}

void
register_job_store_contract_cases(
    std::string const& prefix,
    job_store_factory make_store,
    job_store_fault_injector inject_fault)
{
    register_job_store_contract_cases(prefix, make_store);
    register_case(
        make_case_name(
            prefix,
            "case 8: each method maps a credential expiry and a transport "
            "fault"),
        prefix,
        [make_store, inject_fault] { run_case_8(make_store, inject_fault); });
}

} // namespace cradle
