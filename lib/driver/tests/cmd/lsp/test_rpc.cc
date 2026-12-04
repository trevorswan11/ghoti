#include <sstream>
#include <string>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("read_message parses a well-formed Content-Length frame") {
    const std::string  body{R"({"jsonrpc":"2.0","id":1,"method":"initialize"})"};
    std::istringstream in{fmt::format("Content-Length: {}\r\n\r\n{}", body.size(), body)};
    std::ostringstream errors;

    const auto message = UNWRAP(lsp::read_message(in, errors));
    CHECK(message.at("id") == 1);
    CHECK(message.at("method") == "initialize");
}

TEST_CASE("read_message header matching ignores case") {
    const std::string  body{R"({"jsonrpc":"2.0","method":"initialized"})"};
    std::istringstream in{fmt::format("content-length: {}\r\n\r\n{}", body.size(), body)};
    std::ostringstream errors;

    const auto message = UNWRAP(lsp::read_message(in, errors));
    CHECK(message.at("method") == "initialized");
}

TEST_CASE("read_message returns none on a clean empty stream") {
    std::istringstream in;
    std::ostringstream errors;
    CHECK_FALSE(lsp::read_message(in, errors));
}

TEST_CASE("read_message returns none and logs when Content-Length is missing") {
    std::istringstream in{"Foo: bar\r\n\r\n{}"};
    std::ostringstream errors;
    CHECK_FALSE(lsp::read_message(in, errors));
    CHECK(errors.view().contains("Content-Length"));
}

TEST_CASE("read_message returns none and logs when the body is shorter than advertised") {
    std::istringstream in{"Content-Length: 100\r\n\r\n{}"};
    std::ostringstream errors;
    CHECK_FALSE(lsp::read_message(in, errors));
    CHECK(errors.view().contains("shorter"));
}

TEST_CASE("read_message returns none and logs on invalid JSON") {
    const std::string  body{"not json"};
    std::istringstream in{fmt::format("Content-Length: {}\r\n\r\n{}", body.size(), body)};
    std::ostringstream errors;
    CHECK_FALSE(lsp::read_message(in, errors));
    CHECK(errors.view().contains("parse"));
}

TEST_CASE("read_framed_message distinguishes a recoverable JSON error from a broken frame") {
    const std::string  bad_body{"{nope"};
    const std::string  good_body{R"({"jsonrpc":"2.0","method":"exit"})"};
    std::istringstream in{fmt::format("Content-Length: {}\r\n\r\n{}Content-Length: {}\r\n\r\n{}",
                                      bad_body.size(),
                                      bad_body,
                                      good_body.size(),
                                      good_body)};
    std::ostringstream errors;
    CHECK(UNWRAP_ERR(lsp::read_framed_message(in, errors)) == lsp::read_failure::INVALID_JSON);
    const auto exit_message = UNWRAP(lsp::read_framed_message(in, errors));
    CHECK(exit_message.at("method") == "exit");
    CHECK(UNWRAP_ERR(lsp::read_framed_message(in, errors)) == lsp::read_failure::END_OF_STREAM);
}

TEST_CASE("read_framed_message rejects an absurd Content-Length without allocating it") {
    std::istringstream in{"Content-Length: 99999999999\r\n\r\n{}"};
    std::ostringstream errors;
    CHECK(UNWRAP_ERR(lsp::read_framed_message(in, errors)) == lsp::read_failure::MALFORMED_FRAME);
    CHECK(errors.view().contains("exceeds"));
}

TEST_CASE("write_message frames the body with a matching byte-exact Content-Length") {
    std::ostringstream   out;
    const lsp::json      message{{"jsonrpc", "2.0"}, {"method", "exit"}};
    lsp::write_message(out, message);

    const auto expected_body{message.dump()};
    CHECK(out.view() ==
          fmt::format("Content-Length: {}\r\n\r\n{}", expected_body.size(), expected_body));
}

TEST_CASE("write_message output round-trips through read_message") {
    std::stringstream    channel;
    const lsp::json      sent{{"jsonrpc", "2.0"}, {"id", 7}, {"method", "shutdown"}};
    lsp::write_message(channel, sent);

    std::stringstream errors;
    const auto        received = UNWRAP(lsp::read_message(channel, errors));
    CHECK(received == sent);
}

} // namespace ghoti::tests
