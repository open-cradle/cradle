#include "status_channel_contract.h"

#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "../fake_status_channel.h"
#include "../test_clock.h"

namespace cradle {

namespace {

// A fake status channel with its own manual clock, for one contract case.
// It forwards each port call to the fake channel.
class clocked_fake_channel : public status_channel_intf
{
 public:
    explicit clocked_fake_channel(std::string const& name)
        : channel_{name, clock_}
    {
    }

    std::string const&
    channel_name() const override
    {
        return channel_.channel_name();
    }

    cppcoro::task<std::vector<status_change_message>>
    receive(std::chrono::seconds max_wait) override
    {
        return channel_.receive(max_wait);
    }

    cppcoro::task<void>
    acknowledge(std::vector<std::string> receipts) override
    {
        return channel_.acknowledge(std::move(receipts));
    }

    cppcoro::task<std::string>
    generation() override
    {
        return channel_.generation();
    }

    void
    interrupt() override
    {
        channel_.interrupt();
    }

    test_clock&
    clock()
    {
        return clock_;
    }

    fake_status_channel&
    fake()
    {
        return channel_;
    }

 private:
    // The clock must outlive the channel, thus it comes first.
    test_clock clock_;
    fake_status_channel channel_;
};

// Returns the fake of channel. Throws when channel is not a fake.
clocked_fake_channel&
as_fake(status_channel_intf& channel)
{
    auto* const fake{dynamic_cast<clocked_fake_channel*>(&channel)};
    if (fake == nullptr)
    {
        throw std::logic_error{"the channel is not a fake"};
    }
    return *fake;
}

// Registers the shared status channel contract cases on
// fake_status_channel, before the test session starts.
struct fake_status_channel_contract_registration
{
    fake_status_channel_contract_registration()
    {
        status_channel_contract_hooks hooks;
        hooks.send
            = [](status_channel_intf& channel, versioned_job_record change) {
                  as_fake(channel).fake().send(std::move(change));
              };
        hooks.wait_until_receiving = [](status_channel_intf& channel) {
            if (as_fake(channel).fake().wait_for_idle_receive() == 0)
            {
                throw std::runtime_error{"no receive started to wait"};
            }
        };
        hooks.pass_time
            = [](status_channel_intf& channel, std::chrono::seconds step) {
                  as_fake(channel).clock().advance(step);
              };
        hooks.visibility_timeout
            = fake_status_channel::default_visibility_timeout;
        hooks.recreate = [](status_channel_intf& channel) {
            as_fake(channel).fake().recreate();
        };
        hooks.remove = [](status_channel_intf& channel) {
            as_fake(channel).fake().remove();
        };
        register_status_channel_contract_cases(
            "fake_status_channel",
            [](std::string const& name) {
                return std::make_unique<clocked_fake_channel>(name);
            },
            std::move(hooks));
    }
};

fake_status_channel_contract_registration const the_registration;

} // namespace

} // namespace cradle
