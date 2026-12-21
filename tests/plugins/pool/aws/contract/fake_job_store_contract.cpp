#include "job_store_contract.h"

#include <memory>
#include <optional>
#include <stdexcept>

#include "../fake_job_store.h"

namespace cradle {

namespace {

// Registers the shared job store contract cases on fake_job_store, before
// the test session starts.
struct fake_job_store_contract_registration
{
    fake_job_store_contract_registration()
    {
        register_job_store_contract_cases(
            "fake_job_store",
            [] { return std::make_unique<fake_job_store>(); },
            [](authoritative_job_store_intf& store,
               std::optional<contract_store_fault> fault) {
                auto* fake{dynamic_cast<fake_job_store*>(&store)};
                if (fake == nullptr)
                {
                    throw std::logic_error{"the store is not a fake"};
                }
                if (!fault)
                {
                    fake->set_fault(std::nullopt);
                }
                else if (*fault == contract_store_fault::credentials_expired)
                {
                    fake->set_fault(job_store_fault::credentials_expired);
                }
                else
                {
                    fake->set_fault(job_store_fault::transport);
                }
            });
    }
};

fake_job_store_contract_registration const the_registration;

} // namespace

} // namespace cradle
