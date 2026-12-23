#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>

#include <msgpack.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_packer.h>

namespace cradle {

namespace {

// The number of fields that the current encoding writes. The decoder needs
// at least this number of fields, and ignores the fields after them.
constexpr std::uint32_t known_field_count{10};

} // namespace

bool
is_later_status(
    versioned_job_record const& held, versioned_job_record const& next)
{
    return !is_terminal(held.record.status) && next.version > held.version;
}

mutable_value
serialize_versioned_job_record(versioned_job_record const& value)
{
    // The record is packed as an array of its fields, in a stable order. The
    // first six fields have the same order as the fields of the plain
    // job_record encoding. An empty optional field is packed as nil.
    msgpack_ostream os;
    msgpack_packer packer{os, false};
    packer.pack_array(known_field_count);
    packer.pack(value.record.id);
    packer.pack(value.record.key);
    packer.pack(value.record.pool_name);
    packer.pack(static_cast<std::uint8_t>(value.record.status));
    packer.pack(value.record.output_digest);
    packer.pack(value.record.error);
    packer.pack(value.version);
    packer.pack(value.attempt);
    if (value.wait_reason)
    {
        packer.pack(*value.wait_reason);
    }
    else
    {
        packer.pack_nil();
    }
    if (value.failure_kind)
    {
        packer.pack(static_cast<std::uint8_t>(*value.failure_kind));
    }
    else
    {
        packer.pack_nil();
    }
    return std::move(os).get_blob();
}

versioned_job_record
deserialize_versioned_job_record(mutable_value const& bytes)
{
    // msgpack::unpack throws on malformed bytes. The checks below throw on
    // well-formed content that is not valid.
    msgpack::object_handle oh = msgpack::unpack(
        reinterpret_cast<char const*>(bytes.data()), bytes.size());
    msgpack::object const obj = oh.get();
    if (obj.type != msgpack::type::ARRAY
        || obj.via.array.size < known_field_count)
    {
        throw msgpack::type_error();
    }
    msgpack::object const* const fields = obj.via.array.ptr;
    versioned_job_record value;
    fields[0].convert(value.record.id);
    fields[1].convert(value.record.key);
    fields[2].convert(value.record.pool_name);
    std::uint8_t status_value{};
    fields[3].convert(status_value);
    if (status_value > static_cast<std::uint8_t>(job_status::cancelled))
    {
        throw msgpack::type_error();
    }
    value.record.status = static_cast<job_status>(status_value);
    fields[4].convert(value.record.output_digest);
    fields[5].convert(value.record.error);
    fields[6].convert(value.version);
    fields[7].convert(value.attempt);
    if (fields[8].type != msgpack::type::NIL)
    {
        std::string wait_reason;
        fields[8].convert(wait_reason);
        value.wait_reason = std::move(wait_reason);
    }
    if (fields[9].type != msgpack::type::NIL)
    {
        std::uint8_t kind_value{};
        fields[9].convert(kind_value);
        if (kind_value > static_cast<std::uint8_t>(job_failure_kind::other))
        {
            throw msgpack::type_error();
        }
        value.failure_kind = static_cast<job_failure_kind>(kind_value);
    }
    return value;
}

} // namespace cradle
