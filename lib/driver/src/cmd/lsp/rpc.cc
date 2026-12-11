#include "driver/cmd/lsp/rpc.hh"

#include <algorithm>
#include <ios>
#include <istream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "support/string_utils.hh"

namespace ghoti::lsp {

namespace {

// Parses a "Content-Length: <n>" header; header name matching is case-insensitive per the spec
auto try_parse_content_length(std::string_view line) -> stdx::option<usize> {
    constexpr std::string_view prefix{"Content-Length:"};
    if (!string_utils::starts_with_ci(line, prefix)) { return stdx::none; }

    auto value{stdx::string::substr(line, prefix.size())};
    while (!value.empty() && value.front() == ' ') { value.remove_prefix(1); }
    return string_utils::parse_int<usize>(value);
}

} // namespace

auto read_frame(std::istream& in, std::ostream& error_stream)
    -> stdx::result<std::string, read_failure> {
    PROFILE_FUNCTION();
    using namespace stdx::size_literals;
    // Far beyond any real document; rejecting it avoids allocating whatever a bad header claims
    constexpr usize max_message_bytes{256_MiB};

    stdx::option<usize> content_length;
    std::string         line;
    bool                saw_header{false};
    while (std::getline(in, line)) {
        string_utils::strip_trailing_cr(line);
        if (line.empty()) { break; }
        saw_header = true;
        if (auto length{try_parse_content_length(line)}) { content_length = length; }
    }

    // A clean pipe close between messages surfaces as EOF with nothing parsed yet
    if (!content_length) {
        if (in.eof() && !saw_header) { return stdx::err{read_failure::END_OF_STREAM}; }
        fmt::println(error_stream, "lsp: message missing a valid Content-Length header");
        return stdx::err{read_failure::MALFORMED_FRAME};
    }
    if (*content_length > max_message_bytes) {
        fmt::println(error_stream, "lsp: Content-Length {} exceeds the limit", *content_length);
        return stdx::err{read_failure::MALFORMED_FRAME};
    }

    std::string body(*content_length, '\0');
    in.read(body.data(), static_cast<std::streamsize>(body.size()));
    if (static_cast<usize>(in.gcount()) != *content_length) {
        fmt::println(error_stream, "lsp: message body shorter than Content-Length");
        return stdx::err{read_failure::MALFORMED_FRAME};
    }

    return body;
}

auto read_framed_message(std::istream& in, std::ostream& error_stream)
    -> stdx::result<json, read_failure> {
    const auto body{TRY(read_frame(in, error_stream))};
    auto       parsed{json::parse(body)};
    if (!parsed) {
        fmt::println(error_stream, "lsp: failed to parse message body as JSON");
        return stdx::err{read_failure::INVALID_JSON};
    }
    return std::move(*parsed);
}

auto write_frame(std::ostream& out, std::string_view body) -> void {
    fmt::print(out, "Content-Length: {}\r\n\r\n{}", body.size(), body);
    out.flush();
}

auto read_message(std::istream& in, std::ostream& error_stream) -> stdx::option<json> {
    auto message{read_framed_message(in, error_stream)};
    if (!message) { return stdx::none; }
    return std::move(*message);
}

auto write_message(std::ostream& out, const json& message) -> void {
    PROFILE_FUNCTION();
    const auto body{message.dump()};
    fmt::print(out, "Content-Length: {}\r\n\r\n{}", body.size(), body); // registered nurse
    out.flush();
}

auto invalid_params(std::string message) -> stdx::err<request_error> {
    return stdx::err{request_error{error_code::INVALID_PARAMS, std::move(message)}};
}

auto request_failed(std::string message) -> stdx::err<request_error> {
    return stdx::err{request_error{error_code::REQUEST_FAILED, std::move(message)}};
}

auto has_field(json_view message, std::string_view field, std::string_view needle) -> bool {
    return std::ranges::any_of(message, [&](json_view s) { return s.member(field) == needle; });
}

} // namespace ghoti::lsp
