#include "helpers/ast.hh"

#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/parser.hh"
#include "compiler/syntax/error.hh"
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
