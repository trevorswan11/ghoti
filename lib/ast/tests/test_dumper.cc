#include <sstream>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "support/arena.hh"
#include "ast/dumper.hh"
#include "ast/parser.hh"
#include "syntax/error.hh"
#include "helpers/common.hh"

namespace ghoti::tests {

constexpr std::string_view golden_input{
#include "golden.gh.inc"
};

constexpr std::string_view expected{
#include "dump.inc"
};

TEST_CASE("Comprehensive dump") {
    ast::parser    p{golden_input};
    ghoti::arena   arena;
    ast::AST       ast;
    auto           errors{p.consume(ast, arena)};
    helpers::check_errors<syntax::diagnostic>(errors);

    std::ostringstream oss;
    ast::dumper        dumper{ast, oss};
    dumper.dump();
    CHECK(expected == oss.view());
}

} // namespace ghoti::tests
