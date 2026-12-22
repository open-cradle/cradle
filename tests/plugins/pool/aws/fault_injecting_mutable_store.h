#ifndef CRADLE_TESTS_PLUGINS_POOL_AWS_FAULT_INJECTING_MUTABLE_STORE_H
#define CRADLE_TESTS_PLUGINS_POOL_AWS_FAULT_INJECTING_MUTABLE_STORE_H

#include <cstddef>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <cppcoro/task.hpp>

#include <cradle/inner/storage/digest.h>
#include <cradle/inner/storage/mutable_store_intf.h>

namespace cradle {

// The error that fail_next_put() makes put() throw.
class injected_put_error : public std::runtime_error
{
 public:
    explicit injected_put_error(std::string const& key)
        : std::runtime_error{"injected put failure for key " + key}
    {
    }
};

// A mutable store for tests only. It sends each call to an inner store, but
// it can change the next put on a key. Thus, a test can simulate a crash
// during a write.
//
// The store does not own the inner store. The caller must keep the inner
// store valid for the life of this store. A restart test keeps the inner
// store outside the resources, and wraps it again after the restart. Thus,
// the state stays the same.
//
// A key pattern selects the put that a fault changes. A pattern that ends
// with "*" matches each key that starts with the text before the "*". Each
// other pattern matches only the same key. Each armed fault applies to one
// put only. When more than one armed fault matches a put, the fault that
// the test armed first applies.
//
// All members are safe to call from more than one thread.
class fault_injecting_mutable_store : public mutable_store_intf
{
 public:
    fault_injecting_mutable_store(std::string name, mutable_store_intf& inner);

    std::string const&
    name() const override;

    cppcoro::task<void>
    put(std::string key, mutable_value value) override;

    cppcoro::task<std::optional<mutable_value>>
    get(std::string key) override;

    cppcoro::task<bool>
    exists(std::string key) override;

    // The next matching put stores only the first keep bytes of the value,
    // and returns with no error. When keep is empty, the put stores the
    // first half of the value. The stored value is always shorter than the
    // value, except for an empty value.
    void
    tear_next_put(
        std::string key_pattern, std::optional<std::size_t> keep = {});

    // The next matching put stores nothing, and returns with no error.
    void
    drop_next_put(std::string key_pattern);

    // The next matching put throws injected_put_error. When also_land is
    // true, the put stores the value first. Thus, the caller sees an error,
    // but the value is in the store.
    void
    fail_next_put(std::string key_pattern, bool also_land);

    // Removes all armed faults that did not apply yet.
    void
    clear_faults();

    // Returns the number of armed faults that did not apply yet.
    std::size_t
    pending_faults() const;

    // Returns the number of put calls, also the calls that a fault changed.
    std::size_t
    put_count() const;

    // Returns the number of put calls on key, also the calls that a fault
    // changed.
    std::size_t
    put_count(std::string const& key) const;

    // Returns the key of each put call, in call order.
    std::vector<std::string>
    put_keys() const;

    // Returns the inner store.
    mutable_store_intf&
    inner();

 private:
    enum class fault_kind
    {
        tear,
        drop,
        fail,
        fail_after_land
    };

    struct armed_fault
    {
        std::string pattern;
        fault_kind kind;
        std::optional<std::size_t> keep;
    };

    // Returns true when key matches pattern.
    static bool
    matches(std::string const& pattern, std::string const& key);

    // Records the put on key, and removes and returns the first armed
    // fault that matches key.
    std::optional<armed_fault>
    take_fault(std::string const& key);

    std::string const name_;
    mutable_store_intf& inner_;

    mutable std::mutex mutex_;
    std::vector<armed_fault> faults_;
    std::vector<std::string> put_keys_;
};

} // namespace cradle

#endif
