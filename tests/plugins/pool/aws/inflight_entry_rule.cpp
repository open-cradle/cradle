#include <cradle/plugins/pool/aws/aws_key_conventions.h>

#include <chrono>
#include <cstdint>
#include <optional>

#include <catch2/catch.hpp>

#include <cradle/inner/pool/job_types.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][inflight_rule]";

using std::chrono::hours;
using std::chrono::seconds;
using wall_time = std::chrono::system_clock::time_point;

// The smallest step of the wall clock.
constexpr auto tick{std::chrono::system_clock::duration{1}};

constexpr seconds grace{60};
constexpr hours stale_after{13};

// A fixed creation time, far from the epoch, thus a negative age is
// possible.
wall_time const created{wall_time{} + hours{500000}};

// Makes an entry with the creation time created and the given state.
inflight_entry
make_entry(inflight_entry_state state = inflight_entry_state::open)
{
    inflight_entry entry;
    entry.id = "job-rule";
    entry.created_at = created;
    entry.state = state;
    return entry;
}

// Makes a record of the entry job with the given status.
std::optional<versioned_job_record>
make_record(job_status status, std::uint64_t version = 1)
{
    versioned_job_record value;
    value.record.id = "job-rule";
    value.record.key = "leaf/job-rule";
    value.record.status = status;
    value.version = version;
    value.attempt = 1;
    return value;
}

// Applies the rule with the settings of these tests.
inflight_verdict
classify(
    inflight_entry const& entry,
    std::optional<versioned_job_record> const& record,
    wall_time now,
    std::optional<hours> limit = stale_after)
{
    return classify_inflight_entry(entry, record, now, grace, limit);
}

} // namespace

TEST_CASE("in-flight rule: a closing entry is stale", tag)
{
    auto const entry{make_entry(inflight_entry_state::closing)};
    // The age and the record status have no effect.
    REQUIRE(
        classify(entry, make_record(job_status::running), created)
        == inflight_verdict::stale);
    REQUIRE(
        classify(entry, make_record(job_status::succeeded), created)
        == inflight_verdict::stale);
    REQUIRE(classify(entry, std::nullopt, created) == inflight_verdict::stale);
    REQUIRE(
        classify(entry, make_record(job_status::queued), created - hours{1})
        == inflight_verdict::stale);
}

TEST_CASE("in-flight rule: an absent record uses the grace period", tag)
{
    auto const entry{make_entry()};
    REQUIRE(classify(entry, std::nullopt, created) == inflight_verdict::live);
    // The comparison is strict: an age equal to the grace period is live.
    REQUIRE(
        classify(entry, std::nullopt, created + grace)
        == inflight_verdict::live);
    REQUIRE(
        classify(entry, std::nullopt, created + grace + tick)
        == inflight_verdict::stale);
    // A negative age is live.
    REQUIRE(
        classify(entry, std::nullopt, created - tick)
        == inflight_verdict::live);
    REQUIRE(
        classify(entry, std::nullopt, created - hours{100})
        == inflight_verdict::live);
    // The age limit has no effect on an absent record.
    REQUIRE(
        classify(entry, std::nullopt, created + grace, std::nullopt)
        == inflight_verdict::live);
}

TEST_CASE("in-flight rule: a failed or cancelled record is stale", tag)
{
    auto const entry{make_entry()};
    for (auto const status : {job_status::failed, job_status::cancelled})
    {
        INFO("status " << static_cast<int>(status));
        REQUIRE(
            classify(entry, make_record(status, 3), created)
            == inflight_verdict::stale);
        REQUIRE(
            classify(entry, make_record(status, 3), created - hours{1})
            == inflight_verdict::stale);
        REQUIRE(
            classify(entry, make_record(status, 3), created, std::nullopt)
            == inflight_verdict::stale);
    }
}

TEST_CASE("in-flight rule: a succeeded record is live at each age", tag)
{
    auto const entry{make_entry()};
    auto const record{make_record(job_status::succeeded, 3)};
    REQUIRE(classify(entry, record, created) == inflight_verdict::live);
    REQUIRE(
        classify(entry, record, created + stale_after + hours{1000})
        == inflight_verdict::live);
    REQUIRE(
        classify(entry, record, created + hours{1000}, std::nullopt)
        == inflight_verdict::live);
}

TEST_CASE("in-flight rule: the age limit applies to a non-terminal run", tag)
{
    auto const entry{make_entry()};
    for (auto const status : {job_status::queued, job_status::running})
    {
        INFO("status " << static_cast<int>(status));
        auto const record{make_record(status, 2)};
        REQUIRE(classify(entry, record, created) == inflight_verdict::live);
        // The grace period does not apply to a present record.
        REQUIRE(
            classify(entry, record, created + grace + hours{1})
            == inflight_verdict::live);
        // The comparison is strict.
        REQUIRE(
            classify(entry, record, created + stale_after)
            == inflight_verdict::live);
        REQUIRE(
            classify(entry, record, created + stale_after + tick)
            == inflight_verdict::stale);
        // A negative age is live.
        REQUIRE(
            classify(entry, record, created - stale_after - hours{1})
            == inflight_verdict::live);
        // With no age limit, the rule is off.
        REQUIRE(
            classify(entry, record, created + hours{100000}, std::nullopt)
            == inflight_verdict::live);
    }
}

TEST_CASE("in-flight rule: a requeue does not make an entry stale", tag)
{
    auto const entry{make_entry()};
    auto record{make_record(job_status::queued, 4)};
    record->attempt = 2;
    record->wait_reason = "retry";
    REQUIRE(
        classify(entry, record, created + hours{1}) == inflight_verdict::live);
}
