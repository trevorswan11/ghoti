#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("an untyped argument to a `&T` parameter takes `T`, through branches too") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { a, b };
        const S = struct { x: i32, y: i32 };
        const yes = fn(): bool { return true; };
        const opt = fn(o: &builtin.Option(u8)): i32 { return @as(i32, o.unwrap_or(0)); };
        const first = fn(s: &S): i32 { return s.x; };
        const is_a = fn(e: &E): bool { return *e == .a; };

        pub const main = fn(): i32 {
            if (opt(.some(2)) != 2) return 1;
            if (opt(if (yes()) .some(3) else .none) != 3) return 2;
            if (first(if (yes()) .{ .x = 4, .y = 0 } else .{ .x = 5, .y = 0 }) != 4) return 3;
            if (!is_a(if (yes()) .a else .b)) return 4;
            return 42;
        };
    )") == 42);
}

TEST_CASE("branches of untyped vector and slice literals take the declared type") {
    CHECK(helpers::compile_and_run(R"(
        const yes = fn(): bool { return true; };

        pub const main = fn(): i32 {
            let v: @Vector(2, i32) = if (yes()) .{ 40, 2 } else .{ 0, 0 };
            let s: []u8 = if (yes()) &.{ 1, 2 } else &.{ 3 };
            return v[0] + v[1] + @as(i32, s[1]) - 2;
        };
    )") == 42);
}

TEST_CASE("a folded branch's `.name` takes a union type whose fields aren't resolved yet") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { a, b };

        pub const main = fn(): i32 {
            let u = true;
            let o: builtin.Option(E) = if (u) .none else .some(.a);
            return if (o.is_none()) 42 else 1;
        };
    )") == 42);
}

} // namespace ghoti::tests
