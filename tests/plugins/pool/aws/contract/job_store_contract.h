#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_CONTRACT_JOB_STORE_CONTRACT_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_CONTRACT_JOB_STORE_CONTRACT_H

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>

namespace cradle {

// The shared contract cases of the authoritative job store port. One case
// body runs on each realization of the port: on fake_job_store in the inner
// loop, and on the AWS realization in the emulator and the real AWS layers.
// If a case fails only on the AWS realization, the fake hides a real
// behavior. Then the fake must change together with the case.
//
// This header has the cases 1, 2, 3, 4, 7, and 8 of the AWS-side design
// (section 9.4). The other cases come with the increments that need them.

// Makes a new, empty store for one case.
using job_store_factory
    = std::function<std::unique_ptr<authoritative_job_store_intf>()>;

// A fault that contract case 8 makes the store show.
enum class contract_store_fault : std::uint8_t
{
    transport = 0,
    credentials_expired = 1
};

// Makes the store show fault on each port call, until the next call with an
// empty value. A fake does this with a test control. An AWS realization
// does this through its test environment, for example an emulator.
using job_store_fault_injector = std::function<void(
    authoritative_job_store_intf& store,
    std::optional<contract_store_fault> fault)>;

// Registers the contract cases 1, 2, 3, 4, and 7 as Catch2 test cases.
// Each test case name starts with "job store contract (" + prefix + ")".
// The tags are
// "[plugins][pool][aws][contract]" and "[" + prefix + "]". Call this
// function before the test session starts, for example from the constructor
// of a static object.
void
register_job_store_contract_cases(
    std::string const& prefix, job_store_factory make_store);

// Registers the contract cases 1, 2, 3, 4, 7, and 8. Case 8 uses
// inject_fault.
void
register_job_store_contract_cases(
    std::string const& prefix,
    job_store_factory make_store,
    job_store_fault_injector inject_fault);

} // namespace cradle

#endif
