#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_MIXED_TREE_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_MIXED_TREE_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <cppcoro/task.hpp>
#include <fmt/format.h>

#include <cradle/inner/core/get_unique_string.h>
#include <cradle/inner/core/type_definitions.h>
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/requests/function.h>
#include <cradle/inner/requests/generic.h>
#include <cradle/inner/requests/request_props.h>
#include <cradle/inner/requests/uuid.h>
#include <cradle/inner/resolve/seri_catalog.h>
#include <cradle/inner/storage/digest.h>

// The M2 mixed request tree, for the AWS pool tests. The tree has inputs of
// different types and sizes:
// - a pooled leaf with a large blob input (above the input size boundary,
//   thus conveyed by digest) and a small int input (conveyed inline);
// - a pooled leaf with a std::string input, a double input, and an
//   std::int64_t input (all conveyed inline);
// - a non-pooled leaf with an int input, on the unchanged inline path;
// - a non-pooled root that combines the three results.

namespace cradle {

// The request shape that the worker can make again from a provider id and
// serialized inputs. All leaves use this shape.
using mixed_tree_props
    = request_props<caching_level_type::none, request_function_t::coro>;

// The number of executions of each provider. A resolve that hits the action
// cache does not change the pooled counts.
inline std::atomic<int> mixed_tree_concat_runs{0};
inline std::atomic<int> mixed_tree_describe_runs{0};
inline std::atomic<int> mixed_tree_inline_runs{0};

// Sets all execution counts to zero.
inline void
reset_mixed_tree_counts()
{
    mixed_tree_concat_runs = 0;
    mixed_tree_describe_runs = 0;
    mixed_tree_inline_runs = 0;
}

// A pooled provider whose result shows the full large input and the small
// input.
inline cppcoro::task<blob>
mixed_tree_concat(context_intf&, blob large, int small_value)
{
    ++mixed_tree_concat_runs;
    co_return make_blob(
        fmt::format("concat[{}]:{}", to_string(large), small_value));
}

// A pooled provider whose result shows a string, a double, and a 64-bit
// integer input.
inline cppcoro::task<blob>
mixed_tree_describe(
    context_intf&, std::string label, double scale, std::int64_t count)
{
    ++mixed_tree_describe_runs;
    co_return make_blob(
        fmt::format("describe[{}]:{}:{}", label, scale, count));
}

// A non-pooled provider. No resolver is registered for it, thus a successful
// resolve proves that it took the inline path.
inline cppcoro::task<blob>
mixed_tree_inline(context_intf&, int n)
{
    ++mixed_tree_inline_runs;
    co_return make_blob(fmt::format("inline:{}", n));
}

// The non-pooled root.
inline cppcoro::task<blob>
mixed_tree_root(context_intf&, blob concat, blob describe, blob inline_part)
{
    co_return make_blob(fmt::format(
        "{}|{}|{}",
        to_string(concat),
        to_string(describe),
        to_string(inline_part)));
}

// The input values of one mixed tree.
struct mixed_tree_inputs
{
    blob large{make_blob(std::string(64, 'x'))};
    int small_value{7};
    std::string label{"alpha"};
    double scale{2.5};
    std::int64_t count{-42};
    int inline_value{3};
};

// Returns the result that a correct resolve of the tree gives.
inline std::string
expected_mixed_tree_result(mixed_tree_inputs const& in)
{
    return fmt::format(
        "concat[{}]:{}|describe[{}]:{}:{}|inline:{}",
        to_string(in.large),
        in.small_value,
        in.label,
        in.scale,
        in.count,
        in.inline_value);
}

// The request keys of the two pooled leaves of a tree.
struct mixed_tree_keys
{
    request_key concat;
    request_key describe;
};

// Makes the mixed tree. The uuids start with uuid_prefix. Registers the
// resolvers of the pooled leaves in cat; cat must stay valid while the tree
// resolves. The pooled leaves run on the pool with the name pool_name.
// Returns the root request and the keys of the pooled leaves.
inline auto
make_mixed_tree(
    seri_catalog& cat,
    std::string const& uuid_prefix,
    std::string const& pool_name,
    mixed_tree_inputs const& in)
{
    auto concat_req{rq_function(
        mixed_tree_props{request_uuid{uuid_prefix + "/concat"}},
        mixed_tree_concat,
        in.large,
        in.small_value)};
    cat.register_resolver(concat_req);
    concat_req.set_pool_name(std::optional<std::string>{pool_name});

    auto describe_req{rq_function(
        mixed_tree_props{request_uuid{uuid_prefix + "/describe"}},
        mixed_tree_describe,
        in.label,
        in.scale,
        in.count)};
    cat.register_resolver(describe_req);
    describe_req.set_pool_name(std::optional<std::string>{pool_name});

    auto inline_req{rq_function(
        mixed_tree_props{request_uuid{uuid_prefix + "/inline"}},
        mixed_tree_inline,
        in.inline_value)};

    mixed_tree_keys keys{
        get_unique_string(*concat_req.get_captured_id()),
        get_unique_string(*describe_req.get_captured_id())};

    auto root{rq_function(
        mixed_tree_props{request_uuid{uuid_prefix + "/root"}},
        mixed_tree_root,
        std::move(concat_req),
        std::move(describe_req),
        std::move(inline_req))};
    return std::make_pair(std::move(root), std::move(keys));
}

} // namespace cradle

#endif
