#include <cradle/plugins/pool/aws/cas_checked_ac.h>

#include <stdexcept>
#include <utility>

#include <cradle/inner/storage/cas_intf.h>

namespace cradle {

namespace {

// Returns inner, or throws std::invalid_argument when inner is null.
std::unique_ptr<ac_intf>
require_inner(std::unique_ptr<ac_intf> inner)
{
    if (!inner)
    {
        throw std::invalid_argument{
            "cas_checked_ac needs an inner action cache"};
    }
    return inner;
}

} // namespace

cas_checked_ac::cas_checked_ac(std::unique_ptr<ac_intf> inner, cas_intf& cas)
    : inner_{require_inner(std::move(inner))}, cas_{cas}
{
}

std::string const&
cas_checked_ac::name() const
{
    return inner_->name();
}

cppcoro::task<void>
cas_checked_ac::put(request_key key, digest value)
{
    co_await inner_->put(std::move(key), std::move(value));
}

cppcoro::task<std::optional<digest>>
cas_checked_ac::get(request_key key)
{
    auto opt_digest{co_await inner_->get(std::move(key))};
    if (!opt_digest)
    {
        co_return std::nullopt;
    }
    // An association with no content in the CAS is stale. It is a miss.
    if (!co_await cas_.exists(*opt_digest))
    {
        co_return std::nullopt;
    }
    co_return opt_digest;
}

cppcoro::task<bool>
cas_checked_ac::exists(request_key key)
{
    co_return co_await inner_->exists(std::move(key));
}

ac_intf&
cas_checked_ac::inner()
{
    return *inner_;
}

} // namespace cradle
