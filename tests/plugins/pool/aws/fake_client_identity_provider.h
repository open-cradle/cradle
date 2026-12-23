#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_CLIENT_IDENTITY_PROVIDER_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAKE_CLIENT_IDENTITY_PROVIDER_H

#include <string>
#include <utility>

#include <cradle/plugins/pool/aws/client_identity.h>

namespace cradle {

// A client identity provider that gives a fixed client id, for tests only.
// Thus, two or three clients can run in one test process, each with its
// own id. The provider does not validate the id.
class fake_client_identity_provider : public client_identity_provider_intf
{
 public:
    explicit fake_client_identity_provider(std::string client_id)
        : client_id_{std::move(client_id)}
    {
    }

    std::string const&
    client_id() const override
    {
        return client_id_;
    }

    std::string const&
    source_name() const override
    {
        return source_name_;
    }

 private:
    std::string const client_id_;
    std::string const source_name_{"fake"};
};

} // namespace cradle

#endif
