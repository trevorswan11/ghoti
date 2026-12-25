#include <algorithm>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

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

// #1532: a derive on a type declared in a body or in another type was dropped
TEST_CASE("a derive on a local or nested type implements the interface") {
    const auto body{GENERATE(
        as<std::string_view>{},
        "@[derive(Named)] const In = struct {}; return show(In{});",
        "@[derive(Named)] const In = enum { a, b }; return show(In.b);",
        "@[derive(Named)] const In = union(enum) { a: E, b: E }; let u: In = .{ .a = .{} }; return "
        "show(u);",
        "@[derive(Named)] const In = struct {}; let s = In{}; let d: &dyn Named = &s; "
        "return d.name();",
        "@[derive(Named)] const In = struct { e: E }; return show(In{ .e = .{} });",
        "@[derive(Named)] const Box = fn(comptime T: type): type { return struct { v: T }; }; "
        "return show(Box(E){ .v = .{} });",
        "return show(Outer.Inner{ .x = .{} });",
        "return show(Outer.Box(E){ .v = .{} });",
        "return show(Outer.Inner.Deep{});")};
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const Named = interface {{ pub const name = fn(&self): i32 {{ return 7; }}; }};
        const show = fn(v: impl Named): i32 {{ return v.name(); }};
        @[derive(Named)] const E = struct {{}};
        const Outer = struct {{
            @[derive(Named)] pub const Inner = struct {{
                x: E,
                @[derive(Named)] pub const Deep = struct {{}};
            }};
            @[derive(Named)] pub const Box = fn(comptime T: type): type {{
                return struct {{ v: T }};
            }};
        }};
        pub const main = fn(): i32 {{ {} }};
    )",
                                               body)) == 7);
}

TEST_CASE("a local type compares through its derive, with what the interface requires") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            @[derive(builtin.Comparable)] const Point = struct { x: i32, y: i32 };
            let a: Point = .{ .x = 1, .y = 2 };
            let b: Point = .{ .x = 1, .y = 3 };
            return if (a < b and a != b and a == .{ .x = 1, .y = 2 }) 42 else 1;
        };
    )") == 42);
}

TEST_CASE("a local type's derive can name an interface local to the function") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const Here = interface { pub const here = fn(&self): i32 { return 42; }; };
            @[derive(Here)] const S = struct {};
            return (S{}).here();
        };
    )") == 42);
}

TEST_CASE("a local type in a generic derives for each instance's own fields") {
    CHECK(helpers::compile_and_run(R"(
        const same = fn(comptime T: type, a: T, b: T): i32 {
            @[derive(builtin.PartialEquatable)] const P = struct { v: T };
            let p: P = .{ .v = a };
            return if (p == .{ .v = b }) 1 else 2;
        };
        pub const main = fn(): i32 {
            return same(i32, 4, 4) * 100 + same(bool, true, false) * 10 + same(f32, 1.5, 1.5);
        };
    )") == 121);
}

TEST_CASE("a nested type constructor's derive leaves out the instances its fields don't allow") {
    helpers::expect_accepted(R"(
        const Named = fn(comptime T: type): type {
            @[derive(builtin.Equatable)] const S = struct { v: T };
            return S;
        };
        const Outer = struct {
            @[derive(builtin.Equatable)] pub const Box = fn(comptime T: type): type {
                return struct { v: T };
            };
        };
        const Holder = fn(comptime T: type): type {
            return struct {
                v: T,
                @[derive(builtin.Equatable)] pub const Inner = struct { w: T };
            };
        };
        comptime {
            @assert(@implements(Named(i32), builtin.Equatable));
            @assert(!@implements(Named(f32), builtin.Equatable));
            @assert(@implements(Outer.Box(i32), builtin.Equatable));
            @assert(!@implements(Outer.Box(f32), builtin.Equatable));
            @assert(@implements(Holder(i32).Inner, builtin.Equatable));
            @assert(!@implements(Holder(f32).Inner, builtin.Equatable));
        }
    )");
}

TEST_CASE("a local type is derived the same at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(): i32 {
            @[derive(builtin.Equatable)] const P = struct { x: i32 };
            let p: P = .{ .x = 1 };
            return if (p == p and p != .{ .x = 2 }) 21 else 1;
        };
        const KNOWN = count();
        pub const main = fn(): i32 { return KNOWN + count(); };
    )") == 42);
}

TEST_CASE("a type's own derive is narrower than a negative impl over every type") {
    helpers::expect_accepted(R"(
        const Named = interface { pub const name = fn(&self): i32 { return 7; }; };
        impl(T: type) !Named for T {}
        const Outer = struct { @[derive(Named)] pub const Inner = struct {}; };
        comptime { @assert(@implements(Outer.Inner, Named)); @assert(!@implements(Outer, Named)); }
    )");
}

TEST_CASE("a field a local or nested type can't derive with is reported at the derive") {
    helpers::expect_diagnostics(R"(
pub const main = fn(): i32 {
    @[derive(builtin.Equatable)]
    const Sample = struct { at: u32, value: f64 };
    _ = Sample;
    return 0;
};
)",
                                sema::diagnostic{sema::error::UNMET_BOUND, std::pair{2UZ, 20UZ}});
    helpers::expect_diagnostics(R"(
const Outer = struct {
    @[derive(builtin.Equatable)]
    pub const Sample = struct { at: u32, value: f64 };
};
)",
                                sema::diagnostic{sema::error::UNMET_BOUND, std::pair{2UZ, 20UZ}});
}

TEST_CASE("a derive on a local that can't take one is reported") {
    const auto line{
        GENERATE(as<std::string_view>{},
                 "@[derive(Named)] let x = 1;",
                 "@[derive(Named)] let mut x = 1;",
                 "@[derive(Named)] const x = 1;",
                 "@[derive(Named)] const x = struct { i32, i32 };",
                 "@[derive(Named)] const x = fn(): i32 { return 1; };",
                 "@[derive(Named)] const x = fn(comptime T: type): type { return T; };")};
    CAPTURE(line);
    CHECK(helpers::raised(fmt::format(R"(
        const Named = interface {{ pub const name = fn(&self): i32 {{ return 7; }}; }};
        pub const main = fn(): i32 {{ {} _ = x; return 0; }};
    )",
                                      line),
                          sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("a probe can declare a derived type") {
    helpers::expect_accepted(R"(
        pub const main = fn(): i32 {
            const refused = @compileErrors({
                @[derive(builtin.Equatable)] const P = struct { v: f32 };
                _ = P;
            });
            comptime { @assert(refused.len == 1 and refused[0] == .unmet_bound); }
            return 0;
        };
    )");
}

TEST_CASE("derives at the same place in two modules are named apart") {
    const std::string_view source{R"(
        const Named = interface { pub const name = fn(&self): i32 { return VALUE; }; };
        const VALUE: i32 = 21;
        @[derive(Named)] pub const P = struct {};
        pub const run = fn(): i32 {
            @[derive(Named)] const Local = struct {};
            return (Local{}).name() - VALUE;
        };
    )"};
    const auto             main{fmt::format(R"({}
        import "other.gh" as other;
        pub const main = fn(): i32 {{
            return (P{{}}).name() + (other.P{{}}).name() + run() + other.run();
        }};
    )",
                                            source)};
    CHECK(helpers::compile_and_run(main, {{"other.gh", source}}) == 42);
}

// Each interface a derive brings along was named by its declaration, so two could share a vtable
TEST_CASE("the interfaces a derive brings along keep their own methods through a `dyn`") {
    CHECK(helpers::compile_and_run(R"(
        import "other.gh" as other;
        const Named = interface { pub const a = fn(&self): i32 { return 1; }; };
        const I = interface : Named + other.Named { pub const c = fn(&self): i32 { return 4; }; };
        @[derive(I)] const S = struct {};
        pub const main = fn(): i32 {
            let s = S{};
            let d: &dyn I = &s;
            return d.a() * 100 + d.b() * 10 + d.c();
        };
    )",
                                   {{"other.gh", R"(
        pub const Named = interface { pub const b = fn(&self): i32 { return 2; }; };
    )"}}) == 124);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const J = interface { pub const j = fn(&self): i32 { return 3; }; };
            const I = interface : J { pub const i = fn(&self): i32 { return self.j() + 4; }; };
            @[derive(I)] const S = struct {};
            let s = S{};
            let d: &dyn I = &s;
            return d.i() * 10 + d.j();
        };
    )") == 73);
}

} // namespace ghoti::tests
