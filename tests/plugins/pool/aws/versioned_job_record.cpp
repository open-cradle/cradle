#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>

#include <catch2/catch.hpp>
#include <msgpack.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/storage/digest.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][record_codec]";

// Makes a record in which each field has a value that differs from its
// default value.
versioned_job_record
make_full_record()
{
    versioned_job_record value;
    value.record.id = "job-7f3a";
    value.record.key = "leaf/key/with/slashes";
    value.record.pool_name = "aws-pool-eu";
    value.record.status = job_status::failed;
    value.record.output_digest = "sha256:0123456789abcdef";
    value.record.error = "provider raised an error";
    value.version = std::uint64_t{1} << 40;
    value.attempt = 3;
    value.wait_reason = "retry";
    value.failure_kind = job_failure_kind::attempt_bound_reached;
    return value;
}

// Checks that each field of decoded equals the related field of original.
void
check_equal(
    versioned_job_record const& decoded, versioned_job_record const& original)
{
    REQUIRE(decoded.record.id == original.record.id);
    REQUIRE(decoded.record.key == original.record.key);
    REQUIRE(decoded.record.pool_name == original.record.pool_name);
    REQUIRE(decoded.record.status == original.record.status);
    REQUIRE(decoded.record.output_digest == original.record.output_digest);
    REQUIRE(decoded.record.error == original.record.error);
    REQUIRE(decoded.version == original.version);
    REQUIRE(decoded.attempt == original.attempt);
    REQUIRE(decoded.wait_reason == original.wait_reason);
    REQUIRE(decoded.failure_kind == original.failure_kind);
}

versioned_job_record
round_trip(versioned_job_record const& original)
{
    return deserialize_versioned_job_record(
        serialize_versioned_job_record(original));
}

// Makes a hand-made encoding with field_count fields. A test uses it to
// make content that the encoder cannot make: an out-of-range value, a short
// array, or an array with fields that a later encoding can add. When
// failure_kind is absent, the failure kind field is nil.
mutable_value
pack_raw(
    std::uint32_t field_count,
    std::uint64_t status,
    std::optional<std::uint64_t> failure_kind = std::nullopt)
{
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> packer{buffer};
    packer.pack_array(field_count);
    for (std::uint32_t i = 0; i < field_count; ++i)
    {
        switch (i)
        {
            case 0:
                packer.pack(std::string{"job-raw"});
                break;
            case 1:
                packer.pack(std::string{"leaf/raw"});
                break;
            case 2:
                packer.pack(std::string{"raw-pool"});
                break;
            case 3:
                packer.pack(status);
                break;
            case 4:
                packer.pack(std::string{"digest-raw"});
                break;
            case 5:
                packer.pack(std::string{"error-raw"});
                break;
            case 6:
                packer.pack(std::uint64_t{9});
                break;
            case 7:
                packer.pack(std::uint32_t{2});
                break;
            case 8:
                packer.pack_nil();
                break;
            case 9:
                if (failure_kind)
                {
                    packer.pack(*failure_kind);
                }
                else
                {
                    packer.pack_nil();
                }
                break;
            default:
                // A field that a later encoding can add.
                packer.pack(std::string{"later-field"});
                break;
        }
    }
    return make_blob(std::string{buffer.data(), buffer.size()});
}

} // namespace

TEST_CASE("record codec: a round trip keeps each field", tag)
{
    versioned_job_record const original{make_full_record()};

    auto const bytes{serialize_versioned_job_record(original)};
    auto const decoded{deserialize_versioned_job_record(bytes)};

    check_equal(decoded, original);
    // A second encoding of the decoded record gives the same bytes.
    REQUIRE(serialize_versioned_job_record(decoded) == bytes);
}

TEST_CASE("record codec: absent optional fields stay absent", tag)
{
    versioned_job_record original{make_full_record()};
    original.record.status = job_status::running;
    original.wait_reason = std::nullopt;
    original.failure_kind = std::nullopt;

    auto const decoded{round_trip(original)};

    check_equal(decoded, original);
    REQUIRE_FALSE(decoded.wait_reason.has_value());
    REQUIRE_FALSE(decoded.failure_kind.has_value());
}

TEST_CASE("record codec: each optional field is independent", tag)
{
    SECTION("wait reason present, failure kind absent")
    {
        versioned_job_record original{make_full_record()};
        original.record.status = job_status::queued;
        original.wait_reason = "retry";
        original.failure_kind = std::nullopt;
        check_equal(round_trip(original), original);
    }
    SECTION("wait reason absent, failure kind present")
    {
        versioned_job_record original{make_full_record()};
        original.wait_reason = std::nullopt;
        original.failure_kind = job_failure_kind::provider_error;
        check_equal(round_trip(original), original);
    }
    SECTION("wait reason present and empty")
    {
        // An empty string is a value. It is not the same as an absent
        // wait reason.
        versioned_job_record original{make_full_record()};
        original.wait_reason = std::string{};
        auto const decoded{round_trip(original)};
        REQUIRE(decoded.wait_reason.has_value());
        REQUIRE(decoded.wait_reason->empty());
    }
}

TEST_CASE("record codec: each status and failure kind round-trips", tag)
{
    auto const status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    auto const kind = GENERATE(
        job_failure_kind::provider_error,
        job_failure_kind::attempt_bound_reached,
        job_failure_kind::other);

    versioned_job_record original{make_full_record()};
    original.record.status = status;
    original.failure_kind = kind;

    check_equal(round_trip(original), original);
}

TEST_CASE("record codec: the limits of the numeric fields round-trip", tag)
{
    versioned_job_record original{make_full_record()};

    SECTION("the largest values")
    {
        original.version = std::numeric_limits<std::uint64_t>::max();
        original.attempt = std::numeric_limits<std::uint32_t>::max();
        check_equal(round_trip(original), original);
    }
    SECTION("the default values")
    {
        versioned_job_record const defaults;
        check_equal(round_trip(defaults), defaults);
    }
}

TEST_CASE("record codec: malformed bytes throw", tag)
{
    auto const full_bytes{serialize_versioned_job_record(make_full_record())};
    std::string const full{to_string(full_bytes)};

    SECTION("no bytes")
    {
        REQUIRE_THROWS(deserialize_versioned_job_record(make_blob("")));
    }
    SECTION("a byte that msgpack does not use")
    {
        REQUIRE_THROWS(
            deserialize_versioned_job_record(make_blob(std::string{"\xc1"})));
    }
    SECTION("a truncated encoding")
    {
        REQUIRE_THROWS(deserialize_versioned_job_record(
            make_blob(full.substr(0, full.size() - 1))));
    }
    SECTION("a value that is not an array")
    {
        msgpack::sbuffer buffer;
        msgpack::pack(buffer, std::uint64_t{42});
        REQUIRE_THROWS(deserialize_versioned_job_record(
            make_blob(std::string{buffer.data(), buffer.size()})));
    }
    SECTION("an array with too few fields")
    {
        REQUIRE_THROWS(deserialize_versioned_job_record(pack_raw(9, 0)));
    }
    SECTION("a plain job_record encoding")
    {
        // The plain encoding has six fields only. The versioned decoder
        // must not accept it as a versioned record.
        job_record plain;
        plain.id = "job-plain";
        plain.status = job_status::running;
        REQUIRE_THROWS(
            deserialize_versioned_job_record(serialize_job_record(plain)));
    }
    SECTION("a field with the wrong type")
    {
        // The version field holds a string. The fields before it are valid.
        msgpack::sbuffer buffer;
        msgpack::packer<msgpack::sbuffer> packer{buffer};
        packer.pack_array(10);
        packer.pack(std::string{"job-x"});
        packer.pack(std::string{"leaf/x"});
        packer.pack(std::string{"pool-x"});
        packer.pack(std::uint8_t{1});
        packer.pack(std::string{});
        packer.pack(std::string{});
        packer.pack(std::string{"not a number"});
        packer.pack(std::uint32_t{1});
        packer.pack_nil();
        packer.pack_nil();
        REQUIRE_THROWS(deserialize_versioned_job_record(
            make_blob(std::string{buffer.data(), buffer.size()})));
    }
}

TEST_CASE("record codec: an out-of-range status throws", tag)
{
    // The largest valid status is cancelled (4).
    REQUIRE_NOTHROW(deserialize_versioned_job_record(pack_raw(10, 4)));
    auto const status
        = GENERATE(std::uint64_t{5}, std::uint64_t{255}, std::uint64_t{256});
    REQUIRE_THROWS(deserialize_versioned_job_record(pack_raw(10, status)));
}

TEST_CASE("record codec: an out-of-range failure kind throws", tag)
{
    // The largest valid failure kind is other (2).
    REQUIRE_NOTHROW(deserialize_versioned_job_record(pack_raw(10, 3, 2)));
    auto const kind
        = GENERATE(std::uint64_t{3}, std::uint64_t{255}, std::uint64_t{256});
    REQUIRE_THROWS(deserialize_versioned_job_record(pack_raw(10, 3, kind)));
}

TEST_CASE("record codec: fields after the known fields are ignored", tag)
{
    // A later encoding can add fields after the ten known fields.
    auto const decoded{deserialize_versioned_job_record(pack_raw(12, 3, 1))};

    REQUIRE(decoded.record.id == "job-raw");
    REQUIRE(decoded.record.key == "leaf/raw");
    REQUIRE(decoded.record.pool_name == "raw-pool");
    REQUIRE(decoded.record.status == job_status::failed);
    REQUIRE(decoded.record.output_digest == "digest-raw");
    REQUIRE(decoded.record.error == "error-raw");
    REQUIRE(decoded.version == 9);
    REQUIRE(decoded.attempt == 2);
    REQUIRE_FALSE(decoded.wait_reason.has_value());
    REQUIRE(
        decoded.failure_kind
        == std::optional<job_failure_kind>{
            job_failure_kind::attempt_bound_reached});
}

namespace {

char const order_tag[] = "[plugins][pool][aws][status_order]";

// Makes a record of job "job-order" with the given status, version, and
// attempt.
versioned_job_record
make_order_record(
    job_status status, std::uint64_t version, std::uint32_t attempt = 1)
{
    versioned_job_record value;
    value.record.id = "job-order";
    value.record.key = "leaf/order";
    value.record.pool_name = "aws-pool-order";
    value.record.status = status;
    value.version = version;
    value.attempt = attempt;
    return value;
}

} // namespace

TEST_CASE("status order: a higher version is later", order_tag)
{
    auto const held_status = GENERATE(job_status::queued, job_status::running);
    auto const next_status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    auto const held{make_order_record(held_status, 3)};

    REQUIRE(is_later_status(held, make_order_record(next_status, 4)));
}

TEST_CASE("status order: an equal or lower version is not later", order_tag)
{
    auto const held_status = GENERATE(job_status::queued, job_status::running);
    auto const next_status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    auto const held{make_order_record(held_status, 3)};

    SECTION("a duplicate")
    {
        REQUIRE_FALSE(is_later_status(held, held));
    }
    SECTION("the same version")
    {
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 3)));
    }
    SECTION("a lower version")
    {
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 2)));
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 1)));
    }
    SECTION("a lower version with a higher attempt")
    {
        // The rule does not examine the attempt.
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 2, 5)));
    }
}

TEST_CASE("status order: a held terminal status is never replaced", order_tag)
{
    auto const held_status = GENERATE(
        job_status::succeeded, job_status::failed, job_status::cancelled);
    auto const next_status = GENERATE(
        job_status::queued,
        job_status::running,
        job_status::succeeded,
        job_status::failed,
        job_status::cancelled);
    auto const held{make_order_record(held_status, 5, 2)};

    SECTION("a higher version")
    {
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 6, 2)));
    }
    SECTION("a higher version and a higher attempt")
    {
        REQUIRE_FALSE(
            is_later_status(held, make_order_record(next_status, 6, 3)));
    }
    SECTION("the largest version")
    {
        REQUIRE_FALSE(is_later_status(
            held,
            make_order_record(
                next_status,
                std::numeric_limits<std::uint64_t>::max(),
                std::numeric_limits<std::uint32_t>::max())));
    }
}

TEST_CASE("status order: a requeue is later", order_tag)
{
    // A requeue writes queued, with the next attempt and the next version.
    auto const held_status = GENERATE(job_status::queued, job_status::running);
    auto const held{make_order_record(held_status, 4, 1)};
    auto requeue{make_order_record(job_status::queued, 5, 2)};
    requeue.wait_reason = "retry";

    REQUIRE(is_later_status(held, requeue));

    // After the requeue, an old record of attempt 1 is not later.
    REQUIRE_FALSE(
        is_later_status(requeue, make_order_record(job_status::running, 5)));
    REQUIRE_FALSE(
        is_later_status(requeue, make_order_record(job_status::succeeded, 4)));
    // A record of attempt 2 at a later version is later.
    REQUIRE(is_later_status(
        requeue, make_order_record(job_status::running, 6, 2)));
}

TEST_CASE("status order: a gap in the versions is permitted", order_tag)
{
    auto const held{make_order_record(job_status::queued, 1)};

    REQUIRE(is_later_status(held, make_order_record(job_status::running, 3)));
    REQUIRE(
        is_later_status(held, make_order_record(job_status::succeeded, 100)));
    REQUIRE(is_later_status(
        held,
        make_order_record(
            job_status::failed, std::numeric_limits<std::uint64_t>::max())));

    // The next version after a large held version is later.
    auto const large{make_order_record(
        job_status::running, std::numeric_limits<std::uint64_t>::max() - 1)};
    REQUIRE(is_later_status(
        large,
        make_order_record(
            job_status::succeeded,
            std::numeric_limits<std::uint64_t>::max())));
}
