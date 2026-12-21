#include "status_channel_contract.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>
#include <fmt/format.h>

#include <cradle/inner/pool/job_record.h>
#include <cradle/plugins/pool/aws/aws_pool_errors.h>

namespace cradle {

namespace {

char const contract_tags[] = "[plugins][pool][aws][contract]";

// The real time that a receive can take more than its max_wait before a
// case stops it and fails.
constexpr std::chrono::seconds real_time_margin{10};

// A Catch2 test invoker that runs a function object. Catch2 owns the
// invoker after the registration.
class function_invoker : public Catch::ITestInvoker
{
 public:
    explicit function_invoker(std::function<void()> body)
        : body_{std::move(body)}
    {
    }

    void
    invoke() const override
    {
        body_();
    }

 private:
    std::function<void()> body_;
};

// Registers body as a Catch2 test case with the given name. Catch2 copies
// the name and the tags.
void
register_case(
    std::string const& name,
    std::string const& prefix,
    std::function<void()> body)
{
    std::string const tags{fmt::format("{}[{}]", contract_tags, prefix)};
    Catch::AutoReg const registration{
        new function_invoker{std::move(body)},
        Catch::SourceLineInfo{__FILE__, static_cast<std::size_t>(__LINE__)},
        Catch::StringRef{},
        Catch::NameAndTags{
            Catch::StringRef{name.c_str(), name.size()},
            Catch::StringRef{tags.c_str(), tags.size()}}};
}

// Returns a text that is unique in this process and very probably unique
// across processes. A case on a shared AWS resource must not see the
// messages of an earlier run.
std::string
make_unique_text(std::string const& what)
{
    static std::atomic<std::size_t> counter{0};
    static std::string const run_id{[] {
        std::random_device device;
        return fmt::format("{:08x}{:08x}", device(), device());
    }()};
    return fmt::format("contract-{}-{}-{}", what, run_id, ++counter);
}

// Makes a status change of a new job: running, at the given version.
versioned_job_record
make_change(std::uint64_t version)
{
    versioned_job_record change;
    change.record.id = make_unique_text("job");
    change.record.key = make_unique_text("key");
    change.record.pool_name = "contract_pool";
    change.record.status = job_status::running;
    change.version = version;
    change.attempt = 1;
    return change;
}

// Starts channel.receive(max_wait) on a different thread.
std::future<std::vector<status_change_message>>
start_receive(status_channel_intf& channel, std::chrono::seconds max_wait)
{
    return std::async(std::launch::async, [&channel, max_wait] {
        return cppcoro::sync_wait(channel.receive(max_wait));
    });
}

// Returns the result of a receive that started with start_receive. When
// the receive does not return within limit, interrupts the receive and
// fails the case. Thus, a case that fails does not hang.
std::vector<status_change_message>
finish_receive(
    status_channel_intf& channel,
    std::future<std::vector<status_change_message>>& pending,
    std::chrono::seconds limit)
{
    if (pending.wait_for(limit) != std::future_status::ready)
    {
        channel.interrupt();
        pending.wait();
        FAIL("the receive did not return within " << limit.count() << " s");
    }
    return pending.get();
}

// Runs channel.receive(max_wait), with a real-time limit.
std::vector<status_change_message>
receive_bounded(status_channel_intf& channel, std::chrono::seconds max_wait)
{
    auto pending{start_receive(channel, max_wait)};
    return finish_receive(channel, pending, max_wait + real_time_margin);
}

// Receives until there are count messages or more. Gives up after a fixed
// number of receives.
std::vector<status_change_message>
receive_count(status_channel_intf& channel, std::size_t count)
{
    std::vector<status_change_message> all;
    for (int i = 0; i < 10 && all.size() < count; ++i)
    {
        auto part{receive_bounded(channel, std::chrono::seconds{1})};
        for (auto& message : part)
        {
            all.push_back(std::move(message));
        }
    }
    return all;
}

// Returns the receipts of messages.
std::vector<std::string>
receipts_of(std::vector<status_change_message> const& messages)
{
    std::vector<std::string> receipts;
    for (auto const& message : messages)
    {
        receipts.push_back(message.receipt);
    }
    return receipts;
}

// Case 1: a receive returns the sent records.
void
run_case_1(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    auto const first{make_change(2)};
    auto second{make_change(3)};
    second.record.status = job_status::succeeded;
    second.record.output_digest = "digest-of-contract-result";
    hooks.send(*channel, first);
    hooks.send(*channel, second);

    auto const messages{receive_count(*channel, 2)};
    REQUIRE(messages.size() == 2);
    std::set<std::string> receipts;
    for (auto const& message : messages)
    {
        REQUIRE_FALSE(message.receipt.empty());
        receipts.insert(message.receipt);
        // The channel does not guarantee the order.
        auto const& sent{
            message.change.record.id == first.record.id ? first : second};
        REQUIRE(message.change.record.id == sent.record.id);
        REQUIRE(message.change.record.key == sent.record.key);
        REQUIRE(message.change.record.status == sent.record.status);
        REQUIRE(
            message.change.record.output_digest == sent.record.output_digest);
        REQUIRE(message.change.version == sent.version);
        REQUIRE(message.change.attempt == sent.attempt);
    }
    REQUIRE(receipts.size() == 2);
    cppcoro::sync_wait(channel->acknowledge(receipts_of(messages)));
}

// Case 2: an acknowledged message does not return.
void
run_case_2(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    hooks.send(*channel, make_change(2));
    auto const messages{receive_count(*channel, 1)};
    REQUIRE(messages.size() == 1);
    cppcoro::sync_wait(channel->acknowledge(receipts_of(messages)));

    REQUIRE(receive_bounded(*channel, std::chrono::seconds{0}).empty());
    // Also not after the visibility timeout.
    hooks.pass_time(
        *channel, hooks.visibility_timeout + std::chrono::seconds{1});
    REQUIRE(receive_bounded(*channel, std::chrono::seconds{0}).empty());
}

// Case 3: an unacknowledged message returns after its visibility timeout.
void
run_case_3(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    auto const sent{make_change(4)};
    hooks.send(*channel, sent);
    auto const first{receive_count(*channel, 1)};
    REQUIRE(first.size() == 1);

    // Inside the visibility timeout, the message does not return.
    REQUIRE(receive_bounded(*channel, std::chrono::seconds{0}).empty());

    hooks.pass_time(
        *channel, hooks.visibility_timeout + std::chrono::seconds{1});
    auto const again{receive_count(*channel, 1)};
    REQUIRE(again.size() == 1);
    REQUIRE(again[0].change.record.id == sent.record.id);
    REQUIRE(again[0].change.version == sent.version);
    cppcoro::sync_wait(channel->acknowledge(receipts_of(again)));
}

// Case 4: a receive returns an empty vector at the end of max_wait.
void
run_case_4(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    std::chrono::seconds const max_wait{1};
    auto pending{start_receive(*channel, max_wait)};
    hooks.wait_until_receiving(*channel);
    hooks.pass_time(*channel, max_wait);
    auto const messages{
        finish_receive(*channel, pending, max_wait + real_time_margin)};
    REQUIRE(messages.empty());
}

// Case 5: generation() is stable, and it changes after a recreate.
void
run_case_5(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    auto const first{cppcoro::sync_wait(channel->generation())};
    REQUIRE_FALSE(first.empty());
    REQUIRE(cppcoro::sync_wait(channel->generation()) == first);

    hooks.recreate(*channel);
    auto const second{cppcoro::sync_wait(channel->generation())};
    REQUIRE(second != first);
    REQUIRE(cppcoro::sync_wait(channel->generation()) == second);
}

// Case 6: an absent channel throws status_channel_lost_error.
void
run_case_6(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    hooks.remove(*channel);
    REQUIRE_THROWS_AS(
        receive_bounded(*channel, std::chrono::seconds{1}),
        status_channel_lost_error);
}

// Case 7: interrupt() ends a receive that waits, within max_wait.
void
run_case_7(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const& hooks)
{
    auto channel{make_channel(make_unique_text("channel"))};
    std::chrono::seconds const max_wait{20};
    auto pending{start_receive(*channel, max_wait)};
    hooks.wait_until_receiving(*channel);
    channel->interrupt();
    auto const messages{finish_receive(*channel, pending, max_wait)};
    REQUIRE(messages.empty());
}

// Case 8: a receive with max_wait above 20 seconds throws
// std::invalid_argument.
void
run_case_8(
    status_channel_factory const& make_channel,
    status_channel_contract_hooks const&)
{
    auto channel{make_channel(make_unique_text("channel"))};
    REQUIRE_THROWS_AS(
        receive_bounded(*channel, std::chrono::seconds{21}),
        std::invalid_argument);
}

std::string
make_case_name(std::string const& prefix, std::string const& what)
{
    return fmt::format("status channel contract ({}): {}", prefix, what);
}

} // namespace

void
register_status_channel_contract_cases(
    std::string const& prefix,
    status_channel_factory make_channel,
    status_channel_contract_hooks hooks)
{
    using case_body = void (*)(
        status_channel_factory const&, status_channel_contract_hooks const&);
    struct case_entry
    {
        char const* what;
        case_body body;
    };
    case_entry const cases[] = {
        {"case 1: a receive returns the sent records", &run_case_1},
        {"case 2: an acknowledged message does not return", &run_case_2},
        {"case 3: an unacknowledged message returns after its visibility",
         &run_case_3},
        {"case 4: a receive returns no message at the end of max_wait",
         &run_case_4},
        {"case 5: the generation is stable and changes after a recreate",
         &run_case_5},
        {"case 6: an absent channel throws status_channel_lost_error",
         &run_case_6},
        {"case 7: interrupt ends a receive that waits", &run_case_7},
        {"case 8: a receive wait above 20 s throws invalid_argument",
         &run_case_8},
    };
    for (auto const& entry : cases)
    {
        register_case(
            make_case_name(prefix, entry.what),
            prefix,
            [make_channel, hooks, body = entry.body] {
                body(make_channel, hooks);
            });
    }
}

} // namespace cradle
