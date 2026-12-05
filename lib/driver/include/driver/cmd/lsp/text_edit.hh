#pragma once

#include <string>
#include <string_view>

#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

// How the client counts a position's `character`: UTF-16 code units unless it offered UTF-8
enum class position_encoding : u8 {
    UTF8,
    UTF16,
};

auto               set_position_encoding(position_encoding encoding) noexcept -> void;
[[nodiscard]] auto position_encoding_name(position_encoding encoding) noexcept -> std::string_view;

// Byte offset of `pos` within `text`; a line/column past the end clamps to `text.size()`. The
// `source_file` overloads here find the line from its index rather than scanning for it
[[nodiscard]] auto offset_of(std::string_view text, source_location pos) -> usize;
[[nodiscard]] auto offset_of(const source_file& source, source_location pos) -> usize;

// A file with no text, measuring a location in a file that isn't loaded
[[nodiscard]] auto empty_source() -> const source_file&;

// `text` with each run of whitespace made one space, so written code fits on one line
[[nodiscard]] auto collapse_whitespace(std::string_view text) -> std::string;

// A byte location in `text` as an LSP `Position`
[[nodiscard]] auto client_position(std::string_view text, source_location loc) -> json;
[[nodiscard]] auto client_position(const source_file& source, source_location loc) -> json;
[[nodiscard]] auto source_position(std::string_view text, json_view position)
    -> request_result<source_location>;
[[nodiscard]] auto source_position(const source_file& source, json_view position)
    -> request_result<source_location>;

// Applies a `textDocument/didChange` `contentChanges` array to `text`, in order, materializing
// the resulting full document text. An entry with no "range" key replaces the whole document.
[[nodiscard]] auto apply_content_changes(std::string text, json_view changes)
    -> request_result<std::string>;

} // namespace ghoti::lsp
