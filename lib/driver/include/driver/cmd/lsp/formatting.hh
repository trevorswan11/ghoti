#pragma once

#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

struct formatting_options {
    u16 indent_spaces{4};
    u16 max_width{100};
};

// Produces a TextEdit[] JSON array for `textDocument/formatting`, or nullptr if formatting fails
[[nodiscard]] auto format(std::string_view source_code, formatting_options opts = {}) -> json;

// The edits formatting makes to the top-level declarations on lines `first_line..=last_line`,
// for `textDocument/rangeFormatting` and `onTypeFormatting`, or nullptr if formatting fails
[[nodiscard]] auto format_range(std::string_view   source_code,
                                usize              first_line,
                                usize              last_line,
                                formatting_options opts = {}) -> json;

} // namespace ghoti::lsp
