#pragma once

#include <string>
#include <string_view>

#include <stdx/types.hh>

#include "compiler/syntax/doc.hh"

namespace ghoti::tests::helpers {

auto render_docs(syntax::doc_manager& m,
                 syntax::doc_id       root,
                 u16                  max_width     = 100,
                 u16                  indent_spaces = 4) -> std::string;

// Parses `src`, asserts it has no diagnostics, then runs the AST formatter over it.
auto format_source(std::string_view src, u16 max_width = 100, u16 indent_spaces = 4) -> std::string;

auto round_trips(std::string_view src) -> void;

// Checks that `src` settles, without re-parsing, to what formatting its own output settles to
auto settles_alike(std::string_view src, u16 max_width, u16 indent_spaces = 4) -> void;

} // namespace ghoti::tests::helpers
