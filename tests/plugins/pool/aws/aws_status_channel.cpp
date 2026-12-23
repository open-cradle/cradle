#include <cradle/plugins/pool/aws/client_identity.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/pool/pool_job_status_view.h>
#include <cradle/inner/resolve/resolve_pool.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>
#include <cradle/plugins/pool/aws/aws_pool.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>
#include <cradle/plugins/pool/aws/local_status_mirror.h>
#include <cradle/plugins/pool/aws/status_sync.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

#include "aws_pool_test_helpers.h"
#include "fake_client_identity_provider.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "fake_status_channel.h"
#include "test_clock.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][status_channel]";

std::string const prefix{"fake-status-"};

// Makes a record of job id with the given status and version.
versioned_job_record
make_record(job_id const& id, job_status status, std::uint64_t version)
{
    versioned_job_record value;
    value.record.id = id;
    value.record.key = "leaf/" + id;
    value.record.pool_name = "channel_pool";
    value.record.status = status;
    value.version = version;
    value.attempt = 1;
    return value;
}

// Receives from channel with no wait, and returns the job id and the
// version of each message, in the order of the channel.
std::vector<std::pair<job_id, std::uint64_t>>
receive_now(fake_status_channel& channel)
{
    auto const messages{
        cppcoro::sync_wait(channel.receive(std::chrono::seconds{0}))};
    std::vector<std::pair<job_id, std::uint64_t>> result;
    for (auto const& message : messages)
    {
        result.emplace_back(message.change.record.id, message.change.version);
    }
    return result;
}

// Returns the pool settings of these tests: an input size boundary of 16
// bytes, and the default values for the other settings.
aws_pool_settings
make_pool_settings()
{
    aws_pool_settings settings;
    settings.input_size_boundary = 16;
    return settings;
}

// Returns the settings of the sync component of these tests: the default
// values, with a catch-up receive wait of 0 s. The test clock moves only
// when a test moves it, thus a catch-up receive must not wait on the
// clock.
status_sync_settings
make_sync_settings()
{
    status_sync_settings settings;
    settings.catch_up_receive_wait = std::chrono::seconds{0};
    return settings;
}

// One client of the AWS pool in a process with more clients: its own
// identity, channel, mirror, sync component, and pool. The clients share
// the job store, the dispatch, the CAS, and the action cache.
struct pool_client
{
    fake_client_identity_provider identity;
    std::unique_ptr<status_channel_intf> channel;
    local_status_mirror mirror;
    status_sync sync;
    std::unique_ptr<pool_intf> pool;

    pool_client(
        std::string const& client_id,
        fake_channel_hub& hub,
        fake_job_store& jobs,
        fake_dispatch& dispatch,
        cas_intf& cas,
        ac_intf& ac,
        clock_intf& clock)
        : identity{client_id},
          channel{hub.open_channel(
              make_status_channel_name(hub.prefix(), identity.client_id()))},
          mirror{
              client_id + "/mirror", jobs, std::chrono::seconds{300}, clock},
          sync{
              mirror,
              *channel,
              jobs,
              ac,
              mirror.persistence(),
              clock,
              make_sync_settings()},
          pool{make_aws_pool(
              "aws_pool_" + client_id,
              cas,
              ac,
              mirror,
              jobs,
              dispatch,
              identity,
              make_pool_settings())}
    {
        sync.start();
    }

    ~pool_client()
    {
        cppcoro::sync_wait(sync.shutdown());
    }

    pool_client(pool_client const&) = delete;
    pool_client&
    operator=(pool_client const&)
        = delete;
};

} // namespace

TEST_CASE("per-client channel: the name is the prefix and the client id", tag)
{
    REQUIRE(
        make_status_channel_name(prefix, "client_a") == prefix + "client_a");
    REQUIRE(make_status_channel_name("", "client_b") == "client_b");

    // The limit is 80 characters.
    REQUIRE(status_channel_name_limit == 80);
    std::string const id{"client-1"};
    auto const at_limit{std::string(80 - id.size(), 'q')};
    auto const name{make_status_channel_name(at_limit, id)};
    REQUIRE(name.size() == 80);
    REQUIRE(name == at_limit + id);

    auto const above_limit{std::string(81 - id.size(), 'q')};
    REQUIRE_THROWS_AS(make_status_channel_name(above_limit, id), config_error);
    REQUIRE_THROWS_AS(
        make_status_channel_name("", std::string(81, 'x')), config_error);
}

TEST_CASE(
    "per-client channel: a client receives only from its own channel", tag)
{
    // The clock must outlive the dispatch, the job store, and the clients.
    test_clock clock;
    test_clock_ref clock_ref{clock};
    inner_resources resources{make_inner_tests_config()};
    auto cas{make_memory_cas("shared/cas")};
    auto ac{make_memory_ac("shared/ac")};
    auto hub{std::make_shared<fake_channel_hub>(clock, prefix)};
    fake_job_store jobs{"shared/jobs"};
    jobs.set_hub(hub);
    fake_dispatch dispatch{
        resources, *cas, *ac, jobs, clock, std::chrono::milliseconds{0}};

    {
        pool_client a{"client_a", *hub, jobs, dispatch, *cas, *ac, clock_ref};
        pool_client b{"client_b", *hub, jobs, dispatch, *cas, *ac, clock_ref};
        REQUIRE(a.channel->channel_name() == prefix + "client_a");
        REQUIRE(b.channel->channel_name() == prefix + "client_b");
        auto& channel_a{hub->channel_for("client_a")};
        auto& channel_b{hub->channel_for("client_b")};
        // Each sync component does a catch-up, then goes to live. An idle
        // receive occurs only in the live state.
        REQUIRE(wait_for_sync_state(a.sync, sync_state::live));
        REQUIRE(wait_for_sync_state(b.sync, sync_state::live));
        REQUIRE(channel_a.wait_for_idle_receive() != 0);
        REQUIRE(channel_b.wait_for_idle_receive() != 0);

        // Client a submits a real job, with a blob input and an int
        // input. The job runs to succeeded, and the status reaches the
        // mirror of a through the channel of a.
        seri_catalog cat{resources.get_seri_registry()};
        auto job{make_concat_job(
            cat,
            *a.pool,
            "aws_channel/own_channel",
            make_blob(std::string(32, 'k')),
            -7,
            16)};
        job_id const id{cppcoro::sync_wait(a.pool->submit(job.spec))};
        non_caching_request_resolution_context ctx{resources};
        job_record const record{
            cppcoro::sync_wait(observe_until_terminal(ctx, *a.pool, id))};
        REQUIRE(record.status == job_status::succeeded);
        REQUIRE(channel_a.wait_for_idle_receive() != 0);

        // The channel of a got each write: queued, running, succeeded.
        REQUIRE(channel_a.delivered_count() == 3);
        REQUIRE(channel_a.acknowledged_count() == 3);

        // Client b received from its own channel, which got no message.
        // The mirror of b does not track the job.
        REQUIRE(channel_b.receive_calls() >= 1);
        REQUIRE(channel_b.delivered_count() == 0);
        REQUIRE(channel_b.pending() == 0);
        auto const& view_b{
            dynamic_cast<pool_job_status_view_intf const&>(*b.pool)};
        REQUIRE_FALSE(view_b.find_job_status(job.key).has_value());
        REQUIRE(b.mirror.tracked_non_terminal().empty());

        // The polls read only the mirror.
        REQUIRE(jobs.get_record_calls() == 0);
        REQUIRE(jobs.get_records_calls() == 0);

        cppcoro::sync_wait(a.sync.shutdown());
        cppcoro::sync_wait(b.sync.shutdown());
        REQUIRE(a.sync.state() == sync_state::stopped);
        REQUIRE(b.sync.state() == sync_state::stopped);
    }
    dispatch.stop();
}

TEST_CASE("per-client channel: each tracker of a job gets each write", tag)
{
    test_clock clock;
    auto hub{std::make_shared<fake_channel_hub>(clock, prefix)};
    fake_job_store jobs;
    jobs.set_hub(hub);

    // Client a makes the run. Client c tracks it later. Client b does not
    // track it.
    auto const initial{make_record("job-f", job_status::queued, 1)};
    cppcoro::sync_wait(
        jobs.create_run(initial.record.key, initial, "client_a"));
    cppcoro::sync_wait(jobs.register_tracker("job-f", "client_c"));
    REQUIRE(cppcoro::sync_wait(
        jobs.write_status(make_record("job-f", job_status::running, 2))));

    using received = std::vector<std::pair<job_id, std::uint64_t>>;
    REQUIRE(
        receive_now(hub->channel_for("client_a"))
        == received{{"job-f", 1}, {"job-f", 2}});
    REQUIRE(
        receive_now(hub->channel_for("client_c")) == received{{"job-f", 2}});
    REQUIRE(receive_now(hub->channel_for("client_b")).empty());
}

TEST_CASE("per-client channel: the hub opens only names with its prefix", tag)
{
    test_clock clock;
    fake_channel_hub hub{clock, prefix};
    auto const channel{hub.open_channel(prefix + "client_a")};
    REQUIRE(channel->channel_name() == prefix + "client_a");
    // The handle and channel_for give the same channel.
    hub.channel_for("client_a")
        .send(make_record("job-h", job_status::queued, 1));
    REQUIRE(
        cppcoro::sync_wait(channel->receive(std::chrono::seconds{0})).size()
        == 1);

    REQUIRE_THROWS_AS(
        hub.open_channel("other-prefix-client_a"), std::invalid_argument);
    REQUIRE_THROWS_AS(hub.open_channel(prefix), std::invalid_argument);
}

TEST_CASE("fake status channel: the fault controls", tag)
{
    test_clock clock;
    fake_status_channel channel{prefix + "client_a", clock};
    using received = std::vector<std::pair<job_id, std::uint64_t>>;

    SECTION("drop_next loses the next sends")
    {
        channel.drop_next(1);
        channel.send(make_record("job-1", job_status::queued, 1));
        channel.send(make_record("job-1", job_status::running, 2));
        REQUIRE(channel.dropped_count() == 1);
        REQUIRE(receive_now(channel) == received{{"job-1", 2}});
    }
    SECTION("duplicate_next gives two copies with their own receipts")
    {
        channel.duplicate_next(1);
        channel.send(make_record("job-1", job_status::queued, 1));
        auto const messages{
            cppcoro::sync_wait(channel.receive(std::chrono::seconds{0}))};
        REQUIRE(messages.size() == 2);
        REQUIRE(messages[0].change.version == messages[1].change.version);
        REQUIRE(messages[0].receipt != messages[1].receipt);
    }
    SECTION("reorder_window reverses the next sends")
    {
        channel.reorder_window(3);
        channel.send(make_record("job-1", job_status::queued, 1));
        channel.send(make_record("job-1", job_status::running, 2));
        REQUIRE(channel.pending() == 2);
        REQUIRE(receive_now(channel).empty());
        channel.send(make_record("job-1", job_status::succeeded, 3));
        REQUIRE(
            receive_now(channel)
            == received{{"job-1", 3}, {"job-1", 2}, {"job-1", 1}});
        // The control is off after one window.
        channel.send(make_record("job-2", job_status::queued, 1));
        REQUIRE(receive_now(channel) == received{{"job-2", 1}});
    }
    SECTION("disconnect and reconnect")
    {
        channel.send(make_record("job-1", job_status::queued, 1));
        channel.disconnect();
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(channel.receive(std::chrono::seconds{0})),
            aws_transport_error);
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(channel.acknowledge({})), aws_transport_error);
        // The queue keeps its message.
        REQUIRE(channel.pending() == 1);
        channel.reconnect();
        REQUIRE(receive_now(channel) == received{{"job-1", 1}});
    }
    SECTION("expire_credentials and reconnect")
    {
        channel.expire_credentials();
        REQUIRE_THROWS_AS(
            cppcoro::sync_wait(channel.receive(std::chrono::seconds{0})),
            aws_credentials_expired_error);
        channel.reconnect();
        REQUIRE(receive_now(channel).empty());
    }
    SECTION("a fault ends a receive that waits")
    {
        auto pending{std::async(std::launch::async, [&] {
            return cppcoro::sync_wait(
                channel.receive(std::chrono::seconds{20}));
        })};
        REQUIRE(channel.wait_for_idle_receive() != 0);
        channel.disconnect();
        REQUIRE(
            pending.wait_for(std::chrono::seconds{10})
            == std::future_status::ready);
        REQUIRE_THROWS_AS(pending.get(), aws_transport_error);
    }
    SECTION("an interrupt before a receive ends that receive at once")
    {
        channel.interrupt();
        REQUIRE(cppcoro::sync_wait(channel.receive(std::chrono::seconds{20}))
                    .empty());
        REQUIRE(channel.receive_calls() == 1);
    }
}
