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
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/tracked_job_store.h>

#include "fake_dispatch.h"
#include "fake_status_channel.h"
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

// Waits until sync is in state. Returns false when this does not occur in
// the real-time limit. Uses real time only to wait for the thread of sync.
inline bool
wait_for_sync_state(
    status_sync const& sync,
    sync_state state,
    std::chrono::milliseconds timeout = std::chrono::milliseconds{10000})
{
    return wait_for_condition([&] { return sync.state() == state; }, timeout);
}

// Returns keys with no put of the persisted channel state of pool_name. A
// catch-up of the status sync component puts that value. Thus, a test that
// examines the order of the entry and index puts uses this function.
inline std::vector<std::string>
without_channel_key(
    std::vector<std::string> keys, std::string const& pool_name)
{
    auto const channel_key{tracked_job_channel_key(pool_name)};
    std::erase(keys, channel_key);
    return keys;
}

// After channel reconnected, moves clock in steps of step until a receive
// with no fault waits on channel, and the channel holds no message. Then
// the status sync component applied each held message. Returns false when
// this does not occur after max_steps steps.
//
// The status sync component computes the deadline of its backoff wait from
// the clock. When the clock moves while the component computes the
// deadline, one step is not sufficient. Thus, this function moves the
// clock again until the receive starts. Each step must be longer than the
// longest backoff wait of the test.
inline bool
advance_until_idle_receive(
    test_clock& clock,
    fake_status_channel& channel,
    std::chrono::seconds step,
    int max_steps = 20)
{
    for (int i = 0; i < max_steps; ++i)
    {
        clock.advance(step);
        if (channel.wait_for_idle_receive(std::chrono::milliseconds{500}) != 0)
        {
            return true;
        }
    }
    return false;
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
