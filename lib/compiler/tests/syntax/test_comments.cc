#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/dumper.hh"
#include "helpers/ast.hh"

namespace ghoti::tests {

namespace {

// The AST `source` parses to, which must have no syntax errors
[[nodiscard]] auto dump_of(std::string_view source) -> std::string {
    ghoti::arena       arena;
    const auto         ast{helpers::parse(source, arena)};
    std::ostringstream text;
    ast::dumper{ast, text}.dump();
    return text.str();
}

} // namespace

TEST_CASE("A comment as the first statement in a function body is skipped") {
    CHECK(dump_of(R"(
        const X = 1;

        pub const main = fn(): i32 {
            // an ordinary comment
            return 0;
        };
    )") == dump_of(R"(
        const X = 1;

        pub const main = fn(): i32 {
            return 0;
        };
    )"));
}

TEST_CASE("Comments in every plausible statement position are skipped") {
    CHECK(dump_of(R"(
        const X = 1;

        // leading comment
        pub const main = fn(): i32 { // trailing on brace
            // comment before decl
            let mut sum: i32 = 0; // trailing
            // comment between statements
            if (sum == 0) { // comment in if header context
                sum = sum + 1;
                // comment before closing brace
            }
            for (0..3) |v| { // comment in for header
                sum = sum + v;
            }
            match (sum) {
                // comment inside match
                4 => { sum = sum + 100; },
                _ => {},
            }
            return sum;
            // trailing comment before closing brace
        };
    )") == dump_of(R"(
        const X = 1;

        pub const main = fn(): i32 {
            let mut sum: i32 = 0;
            if (sum == 0) {
                sum = sum + 1;
            }
            for (0..3) |v| {
                sum = sum + v;
            }
            match (sum) {
                4 => { sum = sum + 100; },
                _ => {},
            }
            return sum;
        };
    )"));
}

} // namespace ghoti::tests
