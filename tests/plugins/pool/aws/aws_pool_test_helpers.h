#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_AWS_POOL_TEST_HELPERS_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_AWS_POOL_TEST_HELPERS_H

#include <chrono>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/core/get_unique_string.h>
#include <cradle/inner/core/type_definitions.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/job_spec_builder.h>
#include <cradle/inner/pool/job_types.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/digest.h>

#include "fake_dispatch.h"
#include "mixed_tree.h"
#include "test_clock.h"

namespace cradle {

// Calls done until it gives true, or until timeout ends. Returns the last
// value of done. Uses real time. A test uses this function only to wait for
// a different thread, never to simulate a long time.
template<typename Done>
bool
wait_for_condition(
    Done&& done,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{10000})
{
    auto const end{std::chrono::steady_clock::now() + timeout};
    while (!done())
    {
        if (std::chrono::steady_clock::now() >= end)
        {
            return done();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
    }
    return true;
}

// On destruction, makes each job of dispatch run with no clock wait. A test
// that waits for a resolve on a different thread declares this object after
// the future. Thus, when an assertion stops the test, the resolve ends, and
// the destructor of the future does not block.
class release_jobs_on_exit
{
 public:
    release_jobs_on_exit(fake_dispatch& dispatch, test_clock& clock)
        : dispatch_{dispatch}, clock_{clock}
    {
    }

    ~release_jobs_on_exit()
    {
        dispatch_.set_start_delay(std::chrono::milliseconds{0});
        dispatch_.set_run_duration(std::chrono::hours{0});
        clock_.advance(std::chrono::hours{100000});
    }

    release_jobs_on_exit(release_jobs_on_exit const&) = delete;
    release_jobs_on_exit&
    operator=(release_jobs_on_exit const&)
        = delete;

 private:
    fake_dispatch& dispatch_;
    test_clock& clock_;
};

// One job spec of the concat provider of the mixed tree, with its key.
struct concat_job
{
    job_spec spec;
    request_key key;
};

// Registers the concat provider in cat under uuid, and builds the job spec
// of one concat leaf for pool. The large input goes into the CAS of the
// pool when it is above boundary.
inline concat_job
make_concat_job(
    seri_catalog& cat,
    pool_intf& pool,
    std::string const& uuid,
    blob large,
    int small_value,
    std::size_t boundary)
{
    auto req{rq_function(
        mixed_tree_props{request_uuid{uuid}},
        mixed_tree_concat,
        large,
        small_value)};
    cat.register_resolver(req);
    req.set_pool_name(std::optional<std::string>{pool.name()});
    request_key key{get_unique_string(*req.get_captured_id())};
    std::vector<blob> inputs;
    inputs.push_back(serialize_value(large, true));
    inputs.push_back(serialize_value(small_value, true));
    auto spec{cppcoro::sync_wait(build_job_spec(
        pool.cas(),
        req.get_essentials()->uuid_str,
        key,
        context_id{},
        std::move(inputs),
        boundary))};
    return concat_job{std::move(spec), std::move(key)};
}

} // namespace cradle

#endif
