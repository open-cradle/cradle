#include <cradle/plugins/pool/aws/aws_part2_stubs.h>

#include <string>

#include <catch2/catch.hpp>

#include <cradle/inner/service/config.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/plugins/pool/aws/authoritative_job_store_intf.h>
#include <cradle/plugins/pool/aws/job_dispatch_intf.h>
#include <cradle/plugins/pool/aws/remote_storage.h>
#include <cradle/plugins/pool/aws/status_channel_intf.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][part2_stubs]";

// The text that each placeholder factory puts in its config_error.
std::string const not_available{"not available in this build"};

// Makes a storage config with non-empty fields, thus a factory cannot fail
// for an empty field before it reports that it is not available.
remote_storage_config
make_storage_config()
{
    remote_storage_config config;
    config.store_name = "remote";
    config.region = "eu-west-1";
    config.resource_id = "resource-1";
    return config;
}

} // namespace

TEST_CASE("part 2 stubs: each remote factory is not available", tag)
{
    using Catch::Matchers::Contains;

    SECTION("make_aws_cas_store")
    {
        REQUIRE_THROWS_WITH(
            make_aws_cas_store(make_storage_config()),
            Contains("make_aws_cas_store") && Contains(not_available));
        REQUIRE_THROWS_AS(
            make_aws_cas_store(make_storage_config()), config_error);
    }
    SECTION("make_aws_ac_store")
    {
        REQUIRE_THROWS_WITH(
            make_aws_ac_store(make_storage_config()),
            Contains("make_aws_ac_store") && Contains(not_available));
        REQUIRE_THROWS_AS(
            make_aws_ac_store(make_storage_config()), config_error);
    }
    aws_job_store_settings const settings;
    SECTION("make_aws_job_store")
    {
        REQUIRE_THROWS_WITH(
            make_aws_job_store(make_storage_config(), settings),
            Contains("make_aws_job_store") && Contains(not_available));
        REQUIRE_THROWS_AS(
            make_aws_job_store(make_storage_config(), settings), config_error);
    }
    SECTION("make_aws_dispatch")
    {
        dispatch_config config;
        config.dispatch_name = "dispatch";
        config.region = "eu-west-1";
        config.resource_id = "queue-1";
        config.envelope_resource_id = "bucket-1";
        REQUIRE_THROWS_WITH(
            make_aws_dispatch(config),
            Contains("make_aws_dispatch") && Contains(not_available));
        REQUIRE_THROWS_AS(make_aws_dispatch(config), config_error);
    }
    SECTION("make_aws_status_channel")
    {
        REQUIRE_THROWS_WITH(
            make_aws_status_channel(make_storage_config(), "status-1"),
            Contains("make_aws_status_channel") && Contains(not_available));
        REQUIRE_THROWS_AS(
            make_aws_status_channel(make_storage_config(), "status-1"),
            config_error);
    }
}
