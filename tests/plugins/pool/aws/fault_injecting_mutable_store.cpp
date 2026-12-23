#include "fault_injecting_mutable_store.h"

#include <algorithm>
#include <string>
#include <utility>

#include <cradle/inner/core/type_interfaces.h>

namespace cradle {

fault_injecting_mutable_store::fault_injecting_mutable_store(
    std::string name, mutable_store_intf& inner)
    : name_{std::move(name)}, inner_{inner}
{
}

std::string const&
fault_injecting_mutable_store::name() const
{
    return name_;
}

cppcoro::task<void>
fault_injecting_mutable_store::put(std::string key, mutable_value value)
{
    auto const fault{take_fault(key)};
    if (!fault)
    {
        co_await inner_.put(std::move(key), std::move(value));
        co_return;
    }
    switch (fault->kind)
    {
        case fault_kind::tear: {
            std::size_t keep{fault->keep.value_or(value.size() / 2)};
            if (value.size() > 0 && keep >= value.size())
            {
                keep = value.size() - 1;
            }
            std::string torn{
                reinterpret_cast<char const*>(value.data()), keep};
            co_await inner_.put(std::move(key), make_blob(std::move(torn)));
            co_return;
        }
        case fault_kind::drop:
            co_return;
        case fault_kind::fail:
            throw injected_put_error{key};
        case fault_kind::fail_after_land: {
            std::string const copy{key};
            co_await inner_.put(std::move(key), std::move(value));
            throw injected_put_error{copy};
        }
    }
}

cppcoro::task<std::optional<mutable_value>>
fault_injecting_mutable_store::get(std::string key)
{
    co_return co_await inner_.get(std::move(key));
}

cppcoro::task<bool>
fault_injecting_mutable_store::exists(std::string key)
{
    co_return co_await inner_.exists(std::move(key));
}

void
fault_injecting_mutable_store::tear_next_put(
    std::string key_pattern, std::optional<std::size_t> keep)
{
    std::scoped_lock lock{mutex_};
    faults_.push_back(
        armed_fault{std::move(key_pattern), fault_kind::tear, keep});
}

void
fault_injecting_mutable_store::drop_next_put(std::string key_pattern)
{
    std::scoped_lock lock{mutex_};
    faults_.push_back(
        armed_fault{std::move(key_pattern), fault_kind::drop, {}});
}

void
fault_injecting_mutable_store::fail_next_put(
    std::string key_pattern, bool also_land)
{
    std::scoped_lock lock{mutex_};
    faults_.push_back(armed_fault{
        std::move(key_pattern),
        also_land ? fault_kind::fail_after_land : fault_kind::fail,
        {}});
}

void
fault_injecting_mutable_store::clear_faults()
{
    std::scoped_lock lock{mutex_};
    faults_.clear();
}

std::size_t
fault_injecting_mutable_store::pending_faults() const
{
    std::scoped_lock lock{mutex_};
    return faults_.size();
}

std::size_t
fault_injecting_mutable_store::put_count() const
{
    std::scoped_lock lock{mutex_};
    return put_keys_.size();
}

std::size_t
fault_injecting_mutable_store::put_count(std::string const& key) const
{
    std::scoped_lock lock{mutex_};
    return static_cast<std::size_t>(
        std::count(put_keys_.begin(), put_keys_.end(), key));
}

std::vector<std::string>
fault_injecting_mutable_store::put_keys() const
{
    std::scoped_lock lock{mutex_};
    return put_keys_;
}

mutable_store_intf&
fault_injecting_mutable_store::inner()
{
    return inner_;
}

bool
fault_injecting_mutable_store::matches(
    std::string const& pattern, std::string const& key)
{
    if (!pattern.empty() && pattern.back() == '*')
    {
        auto const prefix{pattern.substr(0, pattern.size() - 1)};
        return key.compare(0, prefix.size(), prefix) == 0;
    }
    return pattern == key;
}

std::optional<fault_injecting_mutable_store::armed_fault>
fault_injecting_mutable_store::take_fault(std::string const& key)
{
    std::scoped_lock lock{mutex_};
    put_keys_.push_back(key);
    auto const it{std::find_if(
        faults_.begin(), faults_.end(), [&key](armed_fault const& fault) {
            return matches(fault.pattern, key);
        })};
    if (it == faults_.end())
    {
        return std::nullopt;
    }
    auto fault{std::move(*it)};
    faults_.erase(it);
    return fault;
}

} // namespace cradle
