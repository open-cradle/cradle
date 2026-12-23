#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include "../../../support/inner_service.h"
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/encodings/msgpack_value.h>
#include <cradle/inner/pool/job_record.h>
#include <cradle/inner/pool/job_spec.h>
#include <cradle/inner/pool/pool_config_keys.h>
#include <cradle/inner/pool/pool_intf.h>
#include <cradle/inner/resolve/resolve_request.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/service/config.h>
#include <cradle/inner/service/resources.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/inner/storage/storage_config_keys.h>
#include <cradle/inner/storage/storage_registration.h>
#include <cradle/plugins/pool/local/pool_registration.h>

#include "fake_aws_pool_env.h"
#include "fake_dispatch.h"
#include "fake_job_store.h"
#include "mixed_tree.h"

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][mixed_tree]";

std::size_t const boundary{16};

// Resolves the mixed tree on a local pool with in-memory storage, through
// the real storage and pool registration dispatchers. Returns the result.
std::string
resolve_on_local_pool(mixed_tree_inputs const& in)
{
    service_config_map config{make_inner_tests_config().get_config_map()};
    config[storage_config_keys::CAS_FACTORY]
        = storage_config_values::MEMORY_CAS;
    config[storage_config_keys::AC_FACTORY] = storage_config_values::MEMORY_AC;
    config[storage_config_keys::MUTABLE_STORE_FACTORY]
        = storage_config_values::MEMORY_MUTABLE_STORE;
    config[pool_config_keys::FACTORY] = pool_config_values::LOCAL_POOL;
    config[pool_config_keys::NAME] = std::string{"local"};
    config[pool_config_keys::INPUT_SIZE_BOUNDARY] = boundary;
    inner_resources resources{service_config{config}};
    register_storage_from_config(resources);
    register_local_pool_from_config(resources);

    seri_catalog cat{resources.get_seri_registry()};
    auto tree{make_mixed_tree(cat, "aws_mixed_tree", "local", in)};
    non_caching_request_resolution_context ctx{resources};
    return to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)));
}

// Finds the accepted spec with key.
job_spec const&
find_spec(std::vector<job_spec> const& specs, request_key const& key)
{
    for (auto const& spec : specs)
    {
        if (spec.key == key)
        {
            return spec;
        }
    }
    FAIL("no dispatched job for key " << key);
    throw std::logic_error{"unreachable"};
}

} // namespace

TEST_CASE("aws pool mixed tree: same result as the local pool", tag)
{
    mixed_tree_inputs const in;
    std::string const expected{expected_mixed_tree_result(in)};

    reset_mixed_tree_counts();
    std::string const local_result{resolve_on_local_pool(in)};
    REQUIRE(local_result == expected);
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(mixed_tree_describe_runs == 1);

    // The same tree on an AWS pool made from fakes, with a zero start
    // delay.
    fake_aws_pool_options options;
    options.input_size_boundary = boundary;
    fake_aws_pool_env env{options};
    reset_mixed_tree_counts();
    seri_catalog cat{env.resources().get_seri_registry()};
    auto tree{make_mixed_tree(cat, "aws_mixed_tree", options.pool_name, in)};
    non_caching_request_resolution_context ctx{env.resources()};

    std::string const aws_result{
        to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)))};
    REQUIRE(aws_result == local_result);

    // Each pooled leaf ran one time as a job, and the non-pooled leaf ran
    // inline.
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(mixed_tree_describe_runs == 1);
    REQUIRE(mixed_tree_inline_runs == 1);
    REQUIRE(env.jobs().create_run_calls() == 2);
    REQUIRE(env.dispatch().dispatch_calls() == 2);
    REQUIRE(env.dispatch().finished_jobs() == 2);

    // The input classification: the large blob goes by digest, and the
    // small inputs go inline.
    auto const specs{env.dispatch().accepted_specs()};
    auto const& concat_spec{find_spec(specs, tree.second.concat)};
    REQUIRE(concat_spec.inputs.size() == 2);
    REQUIRE(std::holds_alternative<digest_input>(concat_spec.inputs[0]));
    REQUIRE(std::holds_alternative<inline_input>(concat_spec.inputs[1]));
    auto const& describe_spec{find_spec(specs, tree.second.describe)};
    REQUIRE(describe_spec.inputs.size() == 3);
    for (auto const& input : describe_spec.inputs)
    {
        REQUIRE(std::holds_alternative<inline_input>(input));
    }
    digest const large_digest{digest_of(serialize_value(in.large, true))};
    REQUIRE(cppcoro::sync_wait(env.cas().exists(large_digest)));

    // Each job ended succeeded at attempt 1. The AC holds both results.
    for (auto const& key : {tree.second.concat, tree.second.describe})
    {
        auto const id{env.jobs().peek_id(key)};
        REQUIRE(id.has_value());
        auto const record{env.jobs().peek_record(*id)};
        REQUIRE(record.has_value());
        REQUIRE(record->record.status == job_status::succeeded);
        REQUIRE(record->attempt == 1);
        REQUIRE(cppcoro::sync_wait(env.ac().get(key)).has_value());
    }

    // The polls read only the mirror.
    REQUIRE(env.jobs().get_record_calls() == 0);

    // A second resolve is an AC hit: the same result, and no new run.
    std::string const second_result{
        to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)))};
    REQUIRE(second_result == aws_result);
    REQUIRE(mixed_tree_concat_runs == 1);
    REQUIRE(mixed_tree_describe_runs == 1);
    REQUIRE(env.jobs().create_run_calls() == 2);
    REQUIRE(env.dispatch().dispatch_calls() == 2);
}

TEST_CASE("aws pool mixed tree: other input values give other results", tag)
{
    // A second set of values: a larger blob, a string with a space, and
    // negative, zero, and large numbers. The result must equal the local
    // result.
    mixed_tree_inputs in;
    in.large = make_blob(std::string(boundary * 64, 'y'));
    in.small_value = 0;
    in.label = "beta gamma";
    in.scale = -0.125;
    in.count = 9000000000;
    in.inline_value = -1;

    reset_mixed_tree_counts();
    std::string const local_result{resolve_on_local_pool(in)};

    fake_aws_pool_options options;
    options.input_size_boundary = boundary;
    fake_aws_pool_env env{options};
    seri_catalog cat{env.resources().get_seri_registry()};
    auto tree{make_mixed_tree(cat, "aws_mixed_tree", options.pool_name, in)};
    non_caching_request_resolution_context ctx{env.resources()};
    std::string const aws_result{
        to_string(cppcoro::sync_wait(resolve_request(ctx, tree.first)))};

    REQUIRE(aws_result == local_result);
    REQUIRE(aws_result == expected_mixed_tree_result(in));
    REQUIRE(env.dispatch().finished_jobs() == 2);
}
