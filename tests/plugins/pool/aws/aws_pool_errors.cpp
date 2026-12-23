#include <cradle/plugins/pool/aws/aws_pool_errors.h>

#include <stdexcept>
#include <string>

#include <catch2/catch.hpp>

#include <cradle/inner/requests/generic.h>

using namespace cradle;

namespace {

char const tag[] = "[plugins][pool][aws][errors]";

// Throws an error of type Error with the given message, and catches it as
// async_error only. Returns the message of the caught error. Fails when the
// error does not get to the async_error handler.
template<typename Error>
std::string
catch_as_async_error(std::string const& message)
{
    try
    {
        throw Error{message};
    }
    catch (async_error const& e)
    {
        return e.what();
    }
    catch (...)
    {
        FAIL("the error was not caught as async_error");
    }
    return {};
}

// True when an error of type Thrown is caught by a handler for type Caught.
template<typename Thrown, typename Caught>
bool
is_caught_as()
{
    try
    {
        throw Thrown{"probe"};
    }
    catch (Caught const&)
    {
        return true;
    }
    catch (...)
    {
        return false;
    }
}

// Checks that an error of type Error is caught by its own handler, and not
// by the handler of each of the other four AWS error classes.
template<typename Error>
void
check_distinct()
{
    REQUIRE(is_caught_as<Error, Error>());
    int caught_by_aws_handlers{0};
    caught_by_aws_handlers += is_caught_as<Error, aws_transport_error>();
    caught_by_aws_handlers
        += is_caught_as<Error, aws_credentials_expired_error>();
    caught_by_aws_handlers += is_caught_as<Error, aws_status_stale_error>();
    caught_by_aws_handlers += is_caught_as<Error, job_record_lost_error>();
    caught_by_aws_handlers += is_caught_as<Error, status_channel_lost_error>();
    // Only the handler of the own class catches the error.
    REQUIRE(caught_by_aws_handlers == 1);
}

} // namespace

TEMPLATE_TEST_CASE(
    "each AWS pool error class is caught as async_error",
    tag,
    aws_transport_error,
    aws_credentials_expired_error,
    aws_status_stale_error,
    job_record_lost_error,
    status_channel_lost_error)
{
    std::string const message{"remote call failed: code 503"};

    REQUIRE(catch_as_async_error<TestType>(message) == message);
    // An async_error is a std::runtime_error, thus a generic handler also
    // catches the error.
    REQUIRE(is_caught_as<TestType, std::runtime_error>());
    // The error is not an async_cancelled, thus the resolve path does not
    // report it as a cancel.
    REQUIRE_FALSE(is_caught_as<TestType, async_cancelled>());
}

TEMPLATE_TEST_CASE(
    "each AWS pool error class is distinct from the other classes",
    tag,
    aws_transport_error,
    aws_credentials_expired_error,
    aws_status_stale_error,
    job_record_lost_error,
    status_channel_lost_error)
{
    check_distinct<TestType>();
}
