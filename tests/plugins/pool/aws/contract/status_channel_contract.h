#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_CONTRACT_STATUS_CHANNEL_CONTRACT_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_CONTRACT_STATUS_CHANNEL_CONTRACT_H

#include <chrono>
#include <functional>
#include <memory>
#include <string>

#include <cradle/plugins/pool/aws/status_channel_intf.h>
#include <cradle/plugins/pool/aws/versioned_job_record.h>

namespace cradle {

// The shared contract cases of the status channel port. One case body runs
// on each realization of the port: on fake_status_channel in the inner
// loop, and on the AWS realization in the emulator and the real AWS
// layers. If a case fails only on the AWS realization, the fake hides a
// real behavior. Then the fake must change together with the case.
//
// The cases are those of the AWS-side design (section 9.4):
// 1. A receive returns the sent records.
// 2. An acknowledged message does not return.
// 3. An unacknowledged message returns after its visibility timeout.
// 4. A receive returns an empty vector at the end of max_wait.
// 5. generation() is stable, and it changes after a recreate.
// 6. An absent channel throws status_channel_lost_error.
// 7. interrupt() ends a receive that waits, within max_wait.
// 8. A receive with max_wait above 20 seconds throws
//    std::invalid_argument (section 7.3 of the CRADLE-side design).
// The fault controls of the fake (drop, reorder, and others) are test aids.
// The cases do not use them.

// Makes a new, empty channel with the given name for one case.
using status_channel_factory
    = std::function<std::unique_ptr<status_channel_intf>(
        std::string const& channel_name)>;

// The operations that a case needs and that the port does not supply. A
// fake does each operation with a test control. An AWS realization does
// each operation through its test environment.
struct status_channel_contract_hooks
{
    // Sends change to channel, as the fan-out of the AWS side does.
    std::function<void(status_channel_intf& channel, versioned_job_record)>
        send;

    // Blocks until a receive on channel waits for messages. The case calls
    // this from a different thread than the receive.
    std::function<void(status_channel_intf& channel)> wait_until_receiving;

    // Makes the time step pass for channel. A fake moves its manual clock.
    // An AWS realization lets the real time pass.
    std::function<void(
        status_channel_intf& channel, std::chrono::seconds step)>
        pass_time;

    // The visibility timeout of a received message.
    std::chrono::seconds visibility_timeout{30};

    // The AWS side makes the channel again: the generation changes.
    std::function<void(status_channel_intf& channel)> recreate;

    // The channel becomes absent.
    std::function<void(status_channel_intf& channel)> remove;
};

// Registers the contract cases 1 to 8 as Catch2 test cases. Each test case
// name starts with "status channel contract (" + prefix + ")". The tags
// are "[plugins][pool][aws][contract]" and "[" + prefix + "]". Call this
// function before the test session starts, for example from the
// constructor of a static object.
void
register_status_channel_contract_cases(
    std::string const& prefix,
    status_channel_factory make_channel,
    status_channel_contract_hooks hooks);

} // namespace cradle

#endif
