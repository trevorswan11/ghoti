#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Whether analyzing `src` reports an error of kind `code` with exactly this message
[[nodiscard]] auto reports(std::string_view src, sema::error code, std::string_view message)
    -> bool {
    const auto found{helpers::analysis_diagnostics(src)};
    return std::ranges::any_of(found.errors, [&](const sema::diagnostic& d) {
        return d.get_error() == code && d.get_message() && *d.get_message() == message;
    });
}

} // namespace

TEST_CASE("a derive implements the interface and the ones it requires") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.Comparable)]
        const Point = struct { x: i32, y: i32 };

        pub const main = fn(): i32 {
            if comptime (!@implements(Point, builtin.PartialEquatable)) @compileError("required");
            let a = Point{ .x = 1, .y = 2 };
            let b = Point{ .x = 1, .y = 3 };
            if (!(a < b) or a == b or a != .{ .x = 1, .y = 2 } or a.max(b) != b) return 1;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a derive on a type constructor applies to each instance its fields allow") {
    helpers::expect_accepted(R"(
        @[derive(builtin.Equatable)]
        const Pair = fn(comptime A: type, comptime B: type): type {
            return struct { first: A, second: B };
        };
        pub const main = fn(): i32 {
            if comptime (!@implements(Pair(i32, bool), builtin.Equatable)) @compileError("bool");
            if comptime (!@implements(Pair(i32, f32), builtin.PartialEquatable)) {
                @compileError("f32 partial");
            }
            if comptime (@implements(Pair(i32, f32), builtin.Equatable)) @compileError("f32");
            let p = Pair(i32, bool){ .first = 1, .second = true };
            return if (p == .{ .first = 1, .second = true }) 0 else 1;
        };
    )");
}

TEST_CASE("a derive orders a union by its tag, then its payload") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.PartialComparable)]
        const Shape = union(enum) { dot: i32, circle: f32 };
        pub const main = fn(): i32 {
            let d: Shape = .{ .dot = 2 };
            let c: Shape = .{ .circle = 1.5 };
            return if (d < c and d != c) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("a derived method never takes a bare name a module's own function has") {
    CHECK(helpers::compile_and_run(R"(
        @[derive(builtin.PartialEquatable)]
        const P = struct { v: i32 };
        const eq = fn(a: i32, b: i32): bool { return a == b; };
        pub const main = fn(): i32 {
            let p = P{ .v = 1 };
            return if (p == p and eq(1, 1)) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("a field that can't take the derived interface is reported at the derive") {
    CHECK(reports(R"(
        @[derive(builtin.Comparable)]
        const Sample = struct { at: u32, value: f64 };
    )",
                  sema::error::UNMET_BOUND,
                  "`Sample` can't derive `Comparable`: field `value` is a 'f64', which doesn't "
                  "implement it"));
}

TEST_CASE("derive applies only to types and type constructors") {
    CHECK(reports(R"(
        @[derive(builtin.Equatable)]
        const x = 5;
    )",
                  sema::error::ILLEGAL_ATTRIBUTE,
                  "Attribute 'derive' applies to a struct, union or enum declaration, or to a type "
                  "constructor: a function of `comptime` parameters returning `type`"));
}

TEST_CASE("a hand-written impl wins over a derive of the same interface") {
    CHECK(reports(R"(
        @[derive(builtin.PartialEquatable)]
        const P = struct { v: i32 };
        impl builtin.PartialEquatable for P {
            pub const eq = fn(&self, other: &P): bool { return true; };
        }
        pub const main = fn(): i32 { let p = P{ .v = 1 }; return if (p == p) 0 else 1; };
    )",
                  sema::error::DUPLICATE_IMPL,
                  "`P` already implements `PartialEquatable` by hand; drop it from the derive"));
}

TEST_CASE("an interface with a member that has no default can't be derived") {
    CHECK(reports(R"(
        const Named = interface { pub const name = fn(&self): i32; };
        @[derive(Named)]
        const P = struct { v: i32 };
    )",
                  sema::error::MISSING_IMPL_METHOD,
                  "`Named` can't be derived: method `name` has no default"));
}

} // namespace ghoti::tests
