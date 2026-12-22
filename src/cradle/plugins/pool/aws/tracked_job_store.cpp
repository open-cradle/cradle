#include <cradle/plugins/pool/aws/tracked_job_store.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <msgpack.hpp>

#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_packer.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/inner/storage/mutable_store_intf.h>

namespace cradle {

namespace {

// The format tags. A later format must use a different tag.
constexpr char entry_tag[] = "cradle.aws_mirror.entry.1";
constexpr char index_tag[] = "cradle.aws_mirror.index.1";
constexpr char channel_tag[] = "cradle.aws_mirror.channel.1";

// The contents of one intact index slot.
struct decoded_index
{
    std::uint64_t sequence{0};
    std::vector<tracked_job> list;
};

// Returns the common prefix of all keys of a pool.
std::string
key_prefix(std::string const& pool_name)
{
    return "aws_mirror/" + pool_name + "/";
}

void
pack_blob(msgpack_packer& packer, blob const& value)
{
    auto const size{static_cast<std::uint32_t>(value.size())};
    packer.pack_bin(size);
    packer.pack_bin_body(reinterpret_cast<char const*>(value.data()), size);
}

// Converts a msgpack bin object to a blob. Throws when obj is not a bin
// object.
blob
unpack_blob(msgpack::object const& obj)
{
    if (obj.type != msgpack::type::BIN)
    {
        throw msgpack::type_error();
    }
    return make_blob(std::string{obj.via.bin.ptr, obj.via.bin.size});
}

// Returns the fields of an array object with at least count fields. Throws
// when obj is not such an array.
msgpack::object const*
array_fields(msgpack::object const& obj, std::uint32_t count)
{
    if (obj.type != msgpack::type::ARRAY || obj.via.array.size < count)
    {
        throw msgpack::type_error();
    }
    return obj.via.array.ptr;
}

// Puts a payload in an envelope: the format tag, the payload, and the
// digest of the payload as the integrity check value.
mutable_value
seal(char const* tag, blob const& payload)
{
    msgpack_ostream os;
    msgpack_packer packer{os, false};
    packer.pack_array(3);
    packer.pack(std::string{tag});
    pack_blob(packer, payload);
    packer.pack(digest_of(payload));
    return std::move(os).get_blob();
}

// Returns the payload of an envelope. Returns std::nullopt when the bytes
// are malformed or torn, when the tag is different, or when the check
// value does not agree with the payload.
std::optional<blob>
open(char const* tag, mutable_value const& bytes)
{
    try
    {
        msgpack::object_handle oh = msgpack::unpack(
            reinterpret_cast<char const*>(bytes.data()), bytes.size());
        auto const* fields{array_fields(oh.get(), 3)};
        std::string stored_tag;
        fields[0].convert(stored_tag);
        if (stored_tag != tag)
        {
            return std::nullopt;
        }
        auto payload{unpack_blob(fields[1])};
        std::string check;
        fields[2].convert(check);
        if (check != digest_of(payload))
        {
            return std::nullopt;
        }
        return payload;
    }
    catch (std::exception const&)
    {
        return std::nullopt;
    }
}

mutable_value
encode_entry(persisted_entry const& entry)
{
    msgpack_ostream os;
    msgpack_packer packer{os, false};
    packer.pack_array(3);
    pack_blob(packer, serialize_versioned_job_record(entry.applied));
    packer.pack(entry.key);
    packer.pack(entry.detached);
    return seal(entry_tag, std::move(os).get_blob());
}

std::optional<persisted_entry>
decode_entry(mutable_value const& bytes)
{
    auto const payload{open(entry_tag, bytes)};
    if (!payload)
    {
        return std::nullopt;
    }
    try
    {
        msgpack::object_handle oh = msgpack::unpack(
            reinterpret_cast<char const*>(payload->data()), payload->size());
        auto const* fields{array_fields(oh.get(), 3)};
        persisted_entry entry;
        entry.applied
            = deserialize_versioned_job_record(unpack_blob(fields[0]));
        fields[1].convert(entry.key);
        fields[2].convert(entry.detached);
        return entry;
    }
    catch (std::exception const&)
    {
        return std::nullopt;
    }
}

mutable_value
encode_index(std::uint64_t sequence, std::vector<tracked_job> const& list)
{
    msgpack_ostream os;
    msgpack_packer packer{os, false};
    packer.pack_array(2);
    packer.pack(sequence);
    packer.pack_array(static_cast<std::uint32_t>(list.size()));
    for (auto const& job : list)
    {
        packer.pack_array(2);
        packer.pack(job.id);
        packer.pack(job.key);
    }
    return seal(index_tag, std::move(os).get_blob());
}

std::optional<decoded_index>
decode_index(mutable_value const& bytes)
{
    auto const payload{open(index_tag, bytes)};
    if (!payload)
    {
        return std::nullopt;
    }
    try
    {
        msgpack::object_handle oh = msgpack::unpack(
            reinterpret_cast<char const*>(payload->data()), payload->size());
        auto const* fields{array_fields(oh.get(), 2)};
        decoded_index index;
        fields[0].convert(index.sequence);
        if (fields[1].type != msgpack::type::ARRAY)
        {
            throw msgpack::type_error();
        }
        auto const& lines{fields[1].via.array};
        for (std::uint32_t i = 0; i < lines.size; ++i)
        {
            auto const* line{array_fields(lines.ptr[i], 2)};
            tracked_job job;
            line[0].convert(job.id);
            line[1].convert(job.key);
            index.list.push_back(std::move(job));
        }
        return index;
    }
    catch (std::exception const&)
    {
        return std::nullopt;
    }
}

mutable_value
encode_channel(
    std::string const& generation, std::chrono::system_clock::time_point at)
{
    auto const at_ms{std::chrono::duration_cast<std::chrono::milliseconds>(
                         at.time_since_epoch())
                         .count()};
    msgpack_ostream os;
    msgpack_packer packer{os, false};
    packer.pack_array(2);
    packer.pack(generation);
    packer.pack(static_cast<std::int64_t>(at_ms));
    return seal(channel_tag, std::move(os).get_blob());
}

// Sets the channel fields of state from bytes. Does nothing when the bytes
// do not pass the check.
void
decode_channel(mutable_value const& bytes, loaded_state& state)
{
    auto const payload{open(channel_tag, bytes)};
    if (!payload)
    {
        return;
    }
    try
    {
        msgpack::object_handle oh = msgpack::unpack(
            reinterpret_cast<char const*>(payload->data()), payload->size());
        auto const* fields{array_fields(oh.get(), 2)};
        std::string generation;
        fields[0].convert(generation);
        std::int64_t at_ms{};
        fields[1].convert(at_ms);
        state.channel_generation = std::move(generation);
        state.last_confirmed
            = std::chrono::system_clock::time_point{std::chrono::duration_cast<
                std::chrono::system_clock::time_point::duration>(
                std::chrono::milliseconds{at_ms})};
    }
    catch (std::exception const&)
    {
        state.channel_generation.reset();
        state.last_confirmed.reset();
    }
}

// Returns the position of the job with id in list, or list.end().
std::vector<tracked_job>::const_iterator
find_job(std::vector<tracked_job> const& list, job_id const& id)
{
    return std::find_if(list.begin(), list.end(), [&id](auto const& job) {
        return job.id == id;
    });
}

} // namespace

std::string
tracked_job_entry_key(std::string const& pool_name, job_id const& id)
{
    return key_prefix(pool_name) + "entry/" + id;
}

std::string
tracked_job_index_key(std::string const& pool_name, int slot)
{
    if (slot != 0 && slot != 1)
    {
        throw std::invalid_argument{"the index slot must be 0 or 1"};
    }
    return key_prefix(pool_name) + (slot == 0 ? "index/A" : "index/B");
}

std::string
tracked_job_channel_key(std::string const& pool_name)
{
    return key_prefix(pool_name) + "channel";
}

tracked_job_store::tracked_job_store(
    mutable_store_intf& durable, std::string pool_name)
    : durable_{durable}, pool_name_{std::move(pool_name)}
{
}

std::string const&
tracked_job_store::pool_name() const
{
    return pool_name_;
}

cppcoro::task<loaded_state>
tracked_job_store::load()
{
    auto lock{co_await mutex_.scoped_lock_async()};
    co_await read_index_locked();
    loaded_state state;
    for (auto const& job : list_)
    {
        auto const bytes{
            co_await durable_.get(tracked_job_entry_key(pool_name_, job.id))};
        std::optional<persisted_entry> entry;
        if (bytes)
        {
            entry = decode_entry(*bytes);
        }
        // An entry for a different job or request key is not valid for
        // this index line.
        if (entry && entry->applied.record.id == job.id
            && entry->key == job.key && entry->applied.record.key == job.key)
        {
            state.entries.push_back(std::move(*entry));
        }
        else
        {
            state.unreadable.push_back(job);
        }
    }
    auto const channel{
        co_await durable_.get(tracked_job_channel_key(pool_name_))};
    if (channel)
    {
        decode_channel(*channel, state);
    }
    co_return state;
}

cppcoro::task<void>
tracked_job_store::add(persisted_entry entry)
{
    auto lock{co_await mutex_.scoped_lock_async()};
    co_await ensure_index_loaded_locked();
    job_id const id{entry.applied.record.id};
    request_key const key{entry.key};
    // Rule: the entry first, then the index.
    co_await durable_.put(
        tracked_job_entry_key(pool_name_, id), encode_entry(entry));
    auto const it{find_job(list_, id)};
    if (it != list_.end() && it->key == key && !index_unknown_)
    {
        co_return;
    }
    auto list{list_};
    auto const pos{find_job(list, id)};
    if (pos != list.end())
    {
        list.erase(pos);
    }
    list.push_back(tracked_job{id, key});
    co_await write_index_locked(std::move(list));
}

cppcoro::task<void>
tracked_job_store::update(persisted_entry entry)
{
    auto lock{co_await mutex_.scoped_lock_async()};
    co_await ensure_index_loaded_locked();
    job_id const id{entry.applied.record.id};
    if (find_job(list_, id) == list_.end())
    {
        co_return;
    }
    co_await durable_.put(
        tracked_job_entry_key(pool_name_, id), encode_entry(entry));
}

cppcoro::task<void>
tracked_job_store::remove(job_id id)
{
    auto lock{co_await mutex_.scoped_lock_async()};
    co_await ensure_index_loaded_locked();
    auto list{list_};
    auto const pos{find_job(list, id)};
    if (pos != list.end())
    {
        list.erase(pos);
    }
    else if (!index_unknown_)
    {
        co_return;
    }
    // When the durable index is unknown, a failed index put can have
    // landed with the job in it. Thus, write the index without the job
    // also when list_ does not hold the job.
    co_await write_index_locked(std::move(list));
}

cppcoro::task<void>
tracked_job_store::record_confirmation(
    std::string channel_generation, std::chrono::system_clock::time_point at)
{
    auto lock{co_await mutex_.scoped_lock_async()};
    co_await durable_.put(
        tracked_job_channel_key(pool_name_),
        encode_channel(channel_generation, at));
}

std::vector<tracked_job>
tracked_job_store::tracked() const
{
    std::scoped_lock lock{list_mutex_};
    return list_;
}

cppcoro::task<void>
tracked_job_store::ensure_index_loaded_locked()
{
    if (!index_loaded_)
    {
        co_await read_index_locked();
    }
}

cppcoro::task<void>
tracked_job_store::read_index_locked()
{
    std::optional<decoded_index> slots[2];
    for (int slot = 0; slot < 2; ++slot)
    {
        auto const bytes{
            co_await durable_.get(tracked_job_index_key(pool_name_, slot))};
        if (bytes)
        {
            slots[slot] = decode_index(*bytes);
        }
    }
    int winner{-1};
    std::uint64_t sequence{0};
    for (int slot = 0; slot < 2; ++slot)
    {
        if (slots[slot] && (winner < 0 || slots[slot]->sequence > sequence))
        {
            winner = slot;
            sequence = slots[slot]->sequence;
        }
    }
    std::vector<tracked_job> list;
    if (winner >= 0)
    {
        list = std::move(slots[winner]->list);
    }
    {
        std::scoped_lock lock{list_mutex_};
        list_ = std::move(list);
    }
    winner_slot_ = winner;
    sequence_ = std::max(sequence_, sequence);
    index_loaded_ = true;
}

cppcoro::task<void>
tracked_job_store::write_index_locked(std::vector<tracked_job> list)
{
    int const target{winner_slot_ == 0 ? 1 : 0};
    // The sequence number goes up also when the put throws. A put that
    // throws can still land, thus the next write must have a higher number.
    sequence_ += 1;
    // Until the put returns, the durable index is unknown. When the put
    // throws, index_unknown_ stays true, and the next add() or remove()
    // writes the index again.
    index_unknown_ = true;
    co_await durable_.put(
        tracked_job_index_key(pool_name_, target),
        encode_index(sequence_, list));
    index_unknown_ = false;
    winner_slot_ = target;
    std::scoped_lock lock{list_mutex_};
    list_ = std::move(list);
}

} // namespace cradle
