#include "helpers/formatter.hh"

#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "ast/dumper.hh"
#include "ast/formatter.hh"
#include "helpers/ast.hh"
#include "support/arena.hh"
#include "syntax/doc.hh"
#include "syntax/layout_engine.hh"

namespace ghoti::tests::helpers {

auto render_docs(syntax::doc_manager& m, syntax::doc_id root, u16 max_width, u16 indent_spaces)
    -> std::string {
    std::ostringstream os;
    syntax::layout_engine{m, max_width, indent_spaces}.render(root, os);
    return os.str();
}

auto format_source(std::string_view src, u16 max_width, u16 indent_spaces) -> std::string {
    ghoti::arena arena;
    const auto   ast{parse(src, arena)};

    return ast::formatter::settled(ast, src, max_width, indent_spaces);
}

auto round_trips(std::string_view src) -> void {
    CHECK(ast::dumper::compare_source_asts(src, format_source(src)));     // default width
    CHECK(ast::dumper::compare_source_asts(src, format_source(src, 24))); // forced to break
    CHECK(format_source(format_source(src)) == format_source(src));       // idempotent
    for (const u16 width : {u16{100}, u16{60}, u16{40}, u16{24}}) { settles_alike(src, width); }
}

auto settles_alike(std::string_view src, u16 max_width, u16 indent_spaces) -> void {
    ghoti::arena arena;
    const auto   ast{parse(src, arena)};
    const auto   settled{ast::formatter::settled(ast, src, max_width, indent_spaces)};
    INFO(fmt::format("at width {}", max_width));
    CHECK(settled == ast::formatter::settled_by_reparsing(ast, src, max_width, indent_spaces));
}

} // namespace ghoti::tests::helpers
