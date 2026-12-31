#include <algorithm>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "helpers/ast.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

namespace {

// The first error of kind `code` that analyzing `src` reports
[[nodiscard]] auto first_error(std::string_view src, sema::error code)
    -> stdx::option<sema::diagnostic> {
    auto       found{helpers::analysis_diagnostics(src)};
    const auto at{std::ranges::find_if(
        found.errors, [&](const sema::diagnostic& d) { return d.get_error() == code; })};
    if (at == found.errors.end()) { return stdx::none; }
    return *at;
}

constexpr std::string_view MAX_OF{R"(
const max_of = fn(comptime T: type, items: []T): T where T: builtin.Comparable + builtin.Copy {
    let mut best = items[0];
    for (items[1..]) |item| {
        if (item > best) best = item;
    }
    return best;
};
)"};

} // namespace

TEST_CASE("a generic function's where clause holds for the arguments it's called with") {
    CHECK(helpers::compile_and_run(std::string{MAX_OF} + R"(
        const same = fn(x: auto): i32 where @TypeOf(x): builtin.PartialEquatable {
            return if (x == x) 1 else 0;
        };
        const Ring = fn(comptime T: type, comptime n: usize): type where (n > 0 and n & (n - 1) == 0) {
            return struct { items: [n]T, head: usize };
        };
        pub const main = fn(): i32 {
            let xs = [_]i32{ 3, 41, 4 };
            let r: Ring(u8, 4) = .{ .items = @splat(0), .head = 0 };
            let offset: i32 = 0;
            let bump = fn(comptime T: type, v: T): T where T: builtin.Comparable |offset| {
                return v + offset;
            };
            return max_of(i32, xs[..]) + same(5) + @as(i32, @intCast(r.head)) + bump(i32, 0);
        };
    )") == 42);
}

TEST_CASE("an unmet bound is reported at the call, with the bound and what's close") {
    const auto d{first_error(std::string{MAX_OF} + R"(
pub const main = fn(): i32 {
    let fs = [_]f32{ 1.0 };
    _ = max_of(f32, fs[..]);
    return 0;
};
)",
                             sema::error::UNMET_BOUND)};
    REQUIRE(d);
    CHECK(d->get_error() == sema::error::UNMET_BOUND);
    REQUIRE(d->get_notes().size() >= 1);
    CHECK(d->get_notes()[0].text ==
          "required by this bound; 'f32' implements 'PartialComparable', but not 'Equatable'");
    REQUIRE(d->get_notes()[0].at);
    CHECK(d->get_notes()[0].at->span.start.line == 1);
}

TEST_CASE("a false where condition is reported at the call") {
    const auto d{first_error(R"(
const Ring = fn(comptime n: usize): type where (n > 0) { return struct { x: [n]u8 }; };
pub const main = fn(): i32 { let r: Ring(0) = .{ .x = .{} }; _ = r; return 0; };
)",
                             sema::error::UNMET_BOUND)};
    REQUIRE(d);
    CHECK(d->get_error() == sema::error::UNMET_BOUND);
}

TEST_CASE("a @compileError in a where condition is the message at the call") {
    constexpr std::string_view SMALL{R"(
const small = fn(comptime T: type): bool {
    if (@sizeOf(T) <= 4) return true;
    @compileError("'" ++ @typeName(T) ++ "' is too big");
};
const f = fn(comptime T: type): i32 where (small(T)) { return 1; };
const Held = fn(comptime T: type): type where (small(T)) { return struct { x: T }; };
)"};
    CHECK(helpers::compile_and_run(std::string{SMALL} +
                                   "pub const main = fn(): i32 { return f(u8); };") == 1);

    const auto call{GENERATE(as<std::string_view>{}, "f(u64)", "@sizeOf(Held(u64))")};
    CAPTURE(call);
    const auto found{helpers::analysis_diagnostics(fmt::format(
        "{}pub const main = fn(): i32 {{\n    _ = {};\n    return 0;\n}};", SMALL, call))};
    REQUIRE(found.errors.size() == 1);
    const auto& d{found.errors[0]};
    CHECK(d.get_error() == sema::error::UNMET_BOUND);
    CHECK(d.get_message() == "'u64' is too big");
    REQUIRE(d.get_span());
    CHECK(d.get_span()->start.line + 1 == 9);
}

TEST_CASE("a where clause naming nothing generic is checked once, where the function is") {
    const auto d{first_error(R"(
const never = fn(): i32 where (@sizeOf(u8) == 2) { return 0; };
pub const main = fn(): i32 { return never(); };
)",
                             sema::error::UNMET_BOUND)};
    REQUIRE(d);
    CHECK(d->get_error() == sema::error::UNMET_BOUND);
}

TEST_CASE("a where clause can only require interfaces") {
    CHECK(first_error(R"(
const f = fn(comptime T: type): i32 where T: i32 { return 0; };
pub const main = fn(): i32 { return f(u8); };
)",
                      sema::error::TYPE_MISMATCH));
}

TEST_CASE("an impl's where clause leaves the impl off the instances it doesn't hold for") {
    helpers::expect_accepted(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) builtin.PartialEquatable for Box(T) where T: builtin.PartialEquatable {}
        const Opaque = struct { x: i32 };
        pub const main = fn(): i32 {
            if comptime (!@implements(Box(i32), builtin.PartialEquatable)) @compileError("i32");
            if comptime (@implements(Box(Opaque), builtin.PartialEquatable)) @compileError("Opaque");
            let b = Box(i32){ .v = 3 };
            return if (b == .{ .v = 3 }) 0 else 1;
        };
    )");
}

TEST_CASE("Option and Result implement the comparison interfaces only as their payloads do") {
    helpers::expect_accepted(R"(
        const check = fn(): void {
            if comptime (!@implements(builtin.Option(i32), builtin.Comparable)) @compileError("i32");
            if comptime (@implements(builtin.Option(f32), builtin.Comparable)) @compileError("f32");
            if comptime (!@implements(builtin.Option(f32), builtin.PartialComparable)) {
                @compileError("f32 partial");
            }
            if comptime (!@implements(builtin.Result(i32, bool), builtin.Equatable)) {
                @compileError("result");
            }
            if comptime (@implements(builtin.Result(f64, bool), builtin.Equatable)) {
                @compileError("result f64");
            }
        };
    )");
}

TEST_CASE("a where clause belongs to a function with a body") {
    helpers::test_parser_fail(
        "const F = fn(x: i32): i32 where (true);",
        syntax::diagnostic{syntax::error::MISPLACED_WHERE, std::pair{0UZ, 26UZ}});
    // An interface's method may only say what its regions outlive
    helpers::test_parser_fail(
        "const I = interface { pub const f = fn(x: auto): i32 where @TypeOf(x): I; };",
        syntax::diagnostic{syntax::error::MISPLACED_WHERE, std::pair{0UZ, 53UZ}});
}

TEST_CASE("where is a keyword") {
    helpers::test_parser_fail(
        "const where = 1;",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 6UZ}});
}

} // namespace ghoti::tests
