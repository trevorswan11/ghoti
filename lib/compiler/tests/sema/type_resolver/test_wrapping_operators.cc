#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("wrapping binary '+%' rejects float operands") {
    helpers::expect_diagnostics(
        "const c = 1.0f32 +% 2.0f32;",
        sema::diagnostic{"operator '+%' expects two integer operands; found 'f32' and 'f32'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{0UZ, 10UZ}});
}

TEST_CASE("wrapping binary '+%' rejects pointer operands") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^i32): void { _ = p +% 1; };",
        sema::diagnostic{"operator '+%' expects two integer operands; found '^i32' and "
                         "'comptime_int'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{0UZ, 39UZ}});
}

TEST_CASE("wrapping compound '+%=' rejects boolean operands") {
    helpers::expect_diagnostics(
        "let mut b: bool = true; b +%= true;",
        sema::diagnostic{"operator '+%' expects two integer operands; found 'bool' and 'bool'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{0UZ, 24UZ}});
}

TEST_CASE("wrapping prefix '-%' rejects float operands") {
    helpers::expect_diagnostics(
        "const f = fn(some_f32: f32): void { _ = -%some_f32; };",
        sema::diagnostic{"operator '-%' expects an integer operand; found 'f32'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{0UZ, 42UZ}});
}

TEST_CASE("wrapping operators accept concrete and comptime integers") {
    helpers::expect_accepted("const c = 1 +% 2;");
    helpers::expect_accepted("const f = fn(a: u8, b: u8): u8 { return a +% b; };");
    helpers::expect_accepted("const f = fn(a: i8): i8 { return -%a; };");
    helpers::expect_accepted("const f = fn(a: u32): u32 { return -%a; };");
    helpers::expect_accepted("const f = fn(a: u8, b: u8): u8 { return a <<% b; };");
}

} // namespace ghoti::tests
