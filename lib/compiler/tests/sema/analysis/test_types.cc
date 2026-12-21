#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// A type written where a value belongs, reported at `col`
[[nodiscard]] auto type_as_value(usize col) -> sema::diagnostic {
    return {sema::error::TYPE_USED_AS_VALUE, std::pair{0UZ, col}};
}

} // namespace

TEST_CASE("A type alias is rejected where a value of that type is expected") {
    helpers::expect_diagnostics("const S = struct { a: i32 }; const w: S = S;",
                                type_as_value(29UZ));
    helpers::expect_diagnostics("const P = ^i32; const q: ^i32 = P;", type_as_value(16UZ));
    helpers::expect_diagnostics("const Box = fn(comptime T: type): type { return struct { v: T }; "
                                "}; const g: bool = Box(i32);",
                                type_as_value(68UZ));
}

TEST_CASE("A type is rejected in assignment, argument, and return positions") {
    helpers::expect_diagnostics("let mut x: i32 = 0; const f = fn(): void { x = u8; };",
                                type_as_value(43UZ));
    helpers::expect_diagnostics(
        "const f = fn(x: i32): i32 { return x; }; const g = fn(): i32 { return f(i32); };",
        type_as_value(71UZ));
    helpers::expect_diagnostics("const f = fn(): i32 { return i32; };", type_as_value(22UZ));
}

TEST_CASE("A type is rejected as an aggregate or array element value") {
    helpers::expect_diagnostics("const S = struct { a: i32 }; const s = S{ .a = i32 };",
                                type_as_value(40UZ));
    helpers::expect_diagnostics("const a = [2]i32{ 1, i32 };", type_as_value(10UZ));
    helpers::expect_diagnostics("const a: [2]i32 = .{ 1, u8 };", type_as_value(0UZ));
}

TEST_CASE("Type-accepting slots and ordinary values are unaffected") {
    helpers::expect_accepted(
        "const f = fn(comptime T: type): usize { return @sizeOf(T); }; const n = f(i32);");
    helpers::expect_accepted("const x: type = i32;");
    helpers::expect_accepted("const T = i32; const x: T = 3; const U = T;");
    helpers::expect_accepted(
        "const Color = enum { red, green }; const c: Color = Color.red; const d: Color = .green;");
    helpers::expect_accepted(
        "const g = fn(x: auto): usize { return @sizeOf(@TypeOf(x)); }; const n = g(3);");
    helpers::expect_accepted("let mut p: i32 = 1; const q: ^i32 = ^p;");
    helpers::expect_accepted("const S = struct { a: i32 }; const s: S = S{ .a = 1 };");
}

} // namespace ghoti::tests
