#pragma once

#include <istream>
#include <ostream>
#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// JSON-RPC and LSP error codes
enum class error_code : i32 {
    PARSE_ERROR            = -32'700,
    INVALID_REQUEST        = -32'600,
    METHOD_NOT_FOUND       = -32'601,
    INVALID_PARAMS         = -32'602,
    INTERNAL_ERROR         = -32'603,
    SERVER_NOT_INITIALIZED = -32'002,
    REQUEST_FAILED         = -32'803,
    REQUEST_CANCELLED      = -32'800,
};

// Why a request is answered with an error instead of a result
struct request_error {
    error_code  code;
    std::string message;
};

template <typename T> using request_result = stdx::result<T, request_error>;

// A request whose parameters don't have the shape its method needs
[[nodiscard]] auto invalid_params(std::string message) -> stdx::err<request_error>;
// A request the server understood but can't carry out, with the reason for the client to show
[[nodiscard]] auto request_failed(std::string message) -> stdx::err<request_error>;

enum class read_failure : u8 {
    END_OF_STREAM,   // clean EOF between messages
    MALFORMED_FRAME, // unusable header or truncated body: the stream cannot be resynchronized
    INVALID_JSON,    // a well-framed body that is not JSON: the next message is still readable
};

// One message off the wire, or why the wire had none
using inbound_message = stdx::result<json, read_failure>;

// Reads one Content-Length framed JSON-RPC message
[[nodiscard]] auto read_framed_message(std::istream& in, std::ostream& error_stream)
    -> stdx::result<json, read_failure>;

// `read_framed_message`, collapsing every failure to none
[[nodiscard]] auto read_message(std::istream& in, std::ostream& error_stream) -> stdx::option<json>;

// Writes one JSON-RPC message with Content-Length framing and flushes immediately
auto write_message(std::ostream& out, const json& message) -> void;

// One framed message's body as it came, unparsed
[[nodiscard]] auto read_frame(std::istream& in, std::ostream& error_stream)
    -> stdx::result<std::string, read_failure>;
// `body` framed as a message, as it is
auto write_frame(std::ostream& out, std::string_view body) -> void;

// Whether an element of the array `message` has a string member `field` equal to `needle`
[[nodiscard]] auto has_field(json_view message, std::string_view field, std::string_view needle)
    -> bool;

} // namespace ghoti::lsp
