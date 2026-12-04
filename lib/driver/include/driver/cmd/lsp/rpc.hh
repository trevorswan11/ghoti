#pragma once

#include <istream>
#include <ostream>
#include <stdexcept>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// A request whose parameters don't have the shape its method needs, answered `InvalidParams`
class invalid_params : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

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

[[nodiscard]] auto
has_field(json_view message, std::string_view field, std::string_view needle) noexcept -> bool;

} // namespace ghoti::lsp
