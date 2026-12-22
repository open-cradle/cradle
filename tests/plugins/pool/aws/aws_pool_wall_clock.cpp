#include <cradle/plugins/pool/aws/aws_pool.h>

#include <chrono>
#include <memory>
#include <optional>
#include <set>
#include <string>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>

#include "aws_pool_test_helpers.h"
#include "fake_client_identity_provider.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][inflight_sharing][wall_clock]";

using std::chrono::hours;
using std::chrono::seconds;
using wall_time = std::chrono::system_clock::time_point;
using tracker_set = std::set<std::string>;

// The smallest step of the wall clock.
constexpr auto tick{std::chrono::system_clock::duration{1}};

constexpr seconds grace{60};
constexpr hours stale_after{13};

// One client of an AWS pool with no status sync component. Its pool gets
// the wall-clock time from the time that wall refers to. All clients use
// the same pool name, thus one job spec has the same key on each pool.
struct wall_clock_client
{
    fake_client_identity_provider identity;
    local_status_mirror mirror;
    std::unique_ptr<pool_intf> pool;

    wall_clock_client(
        std::string const& client_id,
        fake_job_store& jobs,
        fake_dispatch& dispatch,
        cas_intf& cas,
        ac_intf& ac,
        clock_intf& clock,
        wall_time const& wall)
        : identity{client_id},
          mirror{client_id + "/mirror", jobs, seconds{300}, clock},
          pool{make_aws_pool(
              "aws_wall_pool",
              cas,
              ac,
              mirror,
              jobs,
              dispatch,
              identity,
              make_settings(wall))}
    {
    }

    static aws_pool_settings
    make_settings(wall_time const& wall)
    {
        aws_pool_settings settings;
        settings.input_size_boundary = 16;
        settings.record_grace_period = grace;
        settings.inflight_stale_after = stale_after;
        settings.wall_clock = [&wall] { return wall; };
        return settings;
    }
};

} // namespace

TEST_CASE("in-flight sharing: the age rules use the wall clock setting", tag)
{
    // The clock must outlive the dispatch, the job store, and the clients.
    test_clock clock;
    test_clock_ref clock_ref{clock};
    inner_resources resources{make_inner_tests_config()};
    auto cas{make_memory_cas("wall/cas")};
    auto ac{make_memory_ac("wall/ac")};
    fake_job_store jobs{"wall/jobs"};
    fake_dispatch dispatch{
        resources, *cas, *ac, jobs, clock, std::chrono::hours{1}};

    // The manual wall time is far before the real time. Thus, when the
    // pool used the real time, each entry was stale.
    wall_time wall{std::chrono::system_clock::now() - hours{1000}};
    wall_time const created{wall};
    {
        wall_clock_client a{
            "client_a", jobs, dispatch, *cas, *ac, clock_ref, wall};
        wall_clock_client b{
            "client_b", jobs, dispatch, *cas, *ac, clock_ref, wall};
        wall_clock_client c{
            "client_c", jobs, dispatch, *cas, *ac, clock_ref, wall};
        seri_catalog cat{resources.get_seri_registry()};

        SECTION("an absent record: the grace period is strict")
        {
            auto const job{make_concat_job(
                cat,
                *a.pool,
                "wall/absent",
                make_blob(std::string(32, 'w')),
                -3,
                16)};
            job_id const id{cppcoro::sync_wait(a.pool->submit(job.spec))};
            REQUIRE(jobs.set_created_at(job.key, created));
            REQUIRE(jobs.expire_record(id));

            // An age equal to the grace period is live.
            wall = created + grace;
            REQUIRE(cppcoro::sync_wait(b.pool->submit(job.spec)) == id);
            REQUIRE(jobs.trackers(id) == tracker_set{"client_a", "client_b"});

            // One tick more is stale.
            wall = created + grace + tick;
            job_id const new_id{cppcoro::sync_wait(c.pool->submit(job.spec))};
            REQUIRE(new_id != id);
            REQUIRE(jobs.peek_id(job.key) == std::optional<job_id>{new_id});
            REQUIRE(jobs.trackers(new_id) == tracker_set{"client_c"});
            REQUIRE_FALSE(jobs.is_tracker(id, "client_c"));
            REQUIRE(jobs.replace_stale_run_calls() == 1);
        }
        SECTION("a queued run: the age limit is strict")
        {
            auto const job{make_concat_job(
                cat,
                *a.pool,
                "wall/age_limit",
                make_blob(std::string(48, 'v')),
                0,
                16)};
            job_id const id{cppcoro::sync_wait(a.pool->submit(job.spec))};
            REQUIRE(jobs.set_created_at(job.key, created));

            wall = created + stale_after;
            REQUIRE(cppcoro::sync_wait(b.pool->submit(job.spec)) == id);

            wall = created + stale_after + tick;
            job_id const new_id{cppcoro::sync_wait(c.pool->submit(job.spec))};
            REQUIRE(new_id != id);
            REQUIRE(jobs.trackers(new_id) == tracker_set{"client_c"});
            REQUIRE(jobs.replace_stale_run_calls() == 1);
        }
        SECTION("a negative age is live")
        {
            auto const job{make_concat_job(
                cat,
                *a.pool,
                "wall/negative",
                make_blob(std::string(17, 'u')),
                2147483647,
                16)};
            job_id const id{cppcoro::sync_wait(a.pool->submit(job.spec))};
            REQUIRE(jobs.set_created_at(job.key, created));
            REQUIRE(jobs.expire_record(id));

            wall = created - hours{1};
            REQUIRE(cppcoro::sync_wait(b.pool->submit(job.spec)) == id);
            REQUIRE(jobs.replace_stale_run_calls() == 0);
        }
    }
    dispatch.stop();
}
