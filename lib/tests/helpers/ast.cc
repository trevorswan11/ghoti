#include "helpers/ast.hh"

#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "support/arena.hh"
#include "ast/ast.hh"
#include "ast/parser.hh"
#include "syntax/error.hh"
#include "helpers/common.hh"

namespace ghoti::tests::helpers {

auto parse(std::string_view source, ghoti::arena& arena) -> ast::AST {
    ast::parser    p{source};
    ast::AST       parsed;
    const auto     errors{p.consume(parsed, arena)};
    check_errors<syntax::diagnostic>(errors);
    REQUIRE(errors.empty());
    return parsed;
}

} // namespace ghoti::tests::helpers
