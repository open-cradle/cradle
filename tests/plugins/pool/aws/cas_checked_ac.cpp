#include <cradle/plugins/pool/aws/cas_checked_ac.h>

#include <cstddef>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch.hpp>
#include <cppcoro/sync_wait.hpp>

#include <cradle/inner/core/type_definitions.h>
#include <cradle/inner/core/type_interfaces.h>
#include <cradle/inner/storage/ac_intf.h>
#include <cradle/inner/storage/cas_intf.h>
#include <cradle/inner/storage/content_helpers.h>
#include <cradle/inner/storage/memory_ac.h>
#include <cradle/inner/storage/memory_cas.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][cas_checked_ac]";

// A CAS that counts the exists calls, and sends each call to a memory CAS.
class counting_cas : public cas_intf
{
 public:
    std::string const&
    name() const override
    {
        return inner_->name();
    }

    cppcoro::task<void>
    put(digest key, blob content) override
    {
        co_await inner_->put(std::move(key), std::move(content));
    }

    cppcoro::task<std::optional<blob>>
    get(digest key) override
    {
        co_return co_await inner_->get(std::move(key));
    }

    cppcoro::task<bool>
    exists(digest key) override
    {
        ++exists_calls;
        co_return co_await inner_->exists(std::move(key));
    }

    std::size_t exists_calls{0};

 private:
    std::unique_ptr<cas_intf> inner_{make_memory_cas("counting_cas")};
};

// The calls that a recording_ac received, in call order. The test holds
// the log, because the decorator owns the recording_ac.
struct ac_call_log
{
    std::vector<std::string> calls;
};

// An action cache that adds each call to a log, and sends each call to a
// memory action cache.
class recording_ac : public ac_intf
{
 public:
    explicit recording_ac(ac_call_log& log) : log_{log}
    {
    }

    std::string const&
    name() const override
    {
        return inner_->name();
    }

    cppcoro::task<void>
    put(request_key key, digest value) override
    {
        log_.calls.push_back("put " + key + " " + value);
        co_await inner_->put(std::move(key), std::move(value));
    }

    cppcoro::task<std::optional<digest>>
    get(request_key key) override
    {
        log_.calls.push_back("get " + key);
        co_return co_await inner_->get(std::move(key));
    }

    cppcoro::task<bool>
    exists(request_key key) override
    {
        log_.calls.push_back("exists " + key);
        co_return co_await inner_->exists(std::move(key));
    }

 private:
    ac_call_log& log_;
    std::unique_ptr<ac_intf> inner_{make_memory_ac("recording_ac")};
};

// Puts content into cas, and returns its digest.
digest
put_content(cas_intf& cas, std::string const& text)
{
    blob const content{make_blob(text)};
    digest const key{digest_of(content)};
    cppcoro::sync_wait(cas.put(key, content));
    return key;
}

} // namespace

TEST_CASE("cas_checked_ac: a hit with CAS content gives the digest", tag)
{
    counting_cas cas;
    ac_call_log log;
    cas_checked_ac ac{std::make_unique<recording_ac>(log), cas};
    digest const value{put_content(cas, "result content")};
    cppcoro::sync_wait(ac.inner().put("key_a", value));

    auto const got{cppcoro::sync_wait(ac.get("key_a"))};

    REQUIRE(got == std::optional<digest>{value});
    // Each hit causes one existence check on the CAS.
    REQUIRE(cas.exists_calls == 1);
}

TEST_CASE("cas_checked_ac: a hit with no CAS content gives no digest", tag)
{
    counting_cas cas;
    ac_call_log log;
    cas_checked_ac ac{std::make_unique<recording_ac>(log), cas};
    // The association refers to a digest whose content is not in the CAS.
    digest const absent{digest_of(make_blob("content that is not stored"))};
    cppcoro::sync_wait(ac.inner().put("key_b", absent));
    REQUIRE(
        cppcoro::sync_wait(ac.inner().get("key_b"))
        == std::optional<digest>{absent});

    auto const got{cppcoro::sync_wait(ac.get("key_b"))};

    REQUIRE_FALSE(got.has_value());
    REQUIRE(cas.exists_calls == 1);
    // The decorator does not remove the association.
    REQUIRE(cppcoro::sync_wait(ac.exists("key_b")));
}

TEST_CASE("cas_checked_ac: a miss gives no digest and no CAS check", tag)
{
    counting_cas cas;
    ac_call_log log;
    cas_checked_ac ac{std::make_unique<recording_ac>(log), cas};
    put_content(cas, "unrelated content");

    auto const got{cppcoro::sync_wait(ac.get("key_c"))};

    REQUIRE_FALSE(got.has_value());
    REQUIRE(cas.exists_calls == 0);
    REQUIRE(log.calls == std::vector<std::string>{"get key_c"});
}

TEST_CASE("cas_checked_ac: put, exists, and name go to the inner cache", tag)
{
    counting_cas cas;
    ac_call_log log;
    auto inner{std::make_unique<recording_ac>(log)};
    ac_intf* const inner_ptr{inner.get()};
    cas_checked_ac ac{std::move(inner), cas};

    REQUIRE(&ac.inner() == inner_ptr);
    REQUIRE(ac.name() == "recording_ac");
    REQUIRE(&ac.name() == &inner_ptr->name());

    // The association refers to a digest with no CAS content. Thus, the
    // results show that put and exists do not examine the CAS.
    cppcoro::sync_wait(ac.put("key_d", "digest_d"));
    REQUIRE(cppcoro::sync_wait(ac.exists("key_d")));
    REQUIRE_FALSE(cppcoro::sync_wait(ac.exists("key_e")));
    REQUIRE(
        cppcoro::sync_wait(inner_ptr->get("key_d"))
        == std::optional<digest>{"digest_d"});

    REQUIRE(
        log.calls
        == std::vector<std::string>{
            "put key_d digest_d",
            "exists key_d",
            "exists key_e",
            "get key_d"});
    REQUIRE(cas.exists_calls == 0);
}

TEST_CASE("cas_checked_ac: a null inner cache throws invalid_argument", tag)
{
    counting_cas cas;
    REQUIRE_THROWS_AS(
        cas_checked_ac(std::unique_ptr<ac_intf>{}, cas),
        std::invalid_argument);
}
