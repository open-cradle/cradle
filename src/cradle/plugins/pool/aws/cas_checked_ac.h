#ifndef CRADLE_PLUGINS_POOL_AWS_CAS_CHECKED_AC_H
#define CRADLE_PLUGINS_POOL_AWS_CAS_CHECKED_AC_H

#include <memory>
#include <optional>
#include <string>

#include <cppcoro/task.hpp>

#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/digest.h>

namespace cradle {

class cas_intf;

// An action cache that adds a CAS check to an inner action cache. When the
// inner action cache has a digest for a request key, but the CAS does not
// have the content of that digest, get returns std::nullopt. Thus the
// caller sees a stale association as a miss, and submits the job again.
// Each hit of get causes one existence check on the CAS. All other calls go
// to the inner action cache with no change.
class cas_checked_ac : public ac_intf
{
 public:
    // Makes the decorator. It owns inner. It does not own cas; the caller
    // must keep cas valid for the life of this object. Throws
    // std::invalid_argument when inner is null.
    cas_checked_ac(std::unique_ptr<ac_intf> inner, cas_intf& cas);

    // Returns the name of the inner action cache.
    std::string const&
    name() const override;

    // Gives the association to the inner action cache.
    cppcoro::task<void>
    put(request_key key, digest value) override;

    // Returns the digest of the inner action cache when the CAS has the
    // content of that digest. Otherwise returns std::nullopt. Throws when
    // the inner action cache or the CAS throws.
    cppcoro::task<std::optional<digest>>
    get(request_key key) override;

    // Returns the result of the inner action cache. This call does not
    // examine the CAS.
    cppcoro::task<bool>
    exists(request_key key) override;

    // Returns the inner action cache.
    ac_intf&
    inner();

 private:
    std::unique_ptr<ac_intf> inner_;
    cas_intf& cas_;
};

} // namespace cradle

#endif
