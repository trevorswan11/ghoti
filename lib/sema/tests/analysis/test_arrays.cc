#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("Well-formed arrays with structural types") {
    helpers::expect_accepted("const A = struct { a: i32, const b = [_]A{}; };");
    helpers::expect_accepted("const A = struct<'r> { a: []'r A, };");
    helpers::expect_accepted(
        "const A = struct { a: [6]^@This(), const b = fn(c: ^@This()): i32 { return 0; }; };");
    helpers::expect_accepted("const A = union(enum) { a: [4]^@This(), };");
    helpers::expect_accepted("const A = union<'r>(enum) { a: []'r @This(), };");
}

TEST_CASE("an array is not a slice until it is sliced or referenced") {
    // A bare array no longer converts, wherever a slice is expected
    CHECK(helpers::raised("const f = fn(s: []i32): usize { return s.len; };\n"
                          "const g = fn(): usize { let a = [_]i32{ 1, 2 }; return f(a); };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const g = fn(): usize { let a = [_]i32{ 1, 2 }; let s: []i32 = a; "
                          "return s.len; };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const g = fn(c: bool): usize { let a = [_]i32{ 1 }; "
                          "let b = [_]i32{ 1, 2 }; let s = if (c) a else b; return s.len; };",
                          sema::error::NO_PEER_TYPE));

    // `[..]`, a reference, a slice literal, and text known at compile time all do
    helpers::expect_accepted("const f = fn(s: []i32): usize { return s.len; };\n"
                             "const g = fn(): usize { let a = [_]i32{ 1, 2 }; "
                             "return f(a[..]) + f(&a) + f(&.{ 3 }); };");
    helpers::expect_accepted("const f = fn(s: []u8): usize { return s.len; };\n"
                             "const g = fn(c: bool): usize { let s = if (c) \"ab\" else \"abc\"; "
                             "return f(\"text\") + s.len; };");
}

TEST_CASE("an array or slice element cannot be a reference") {
    CHECK(helpers::raised("const f = fn(): void { let mut a: [2]&i32 = undefined; _ = a; };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(helpers::raised("const f = fn(s: []&mut i32): void { _ = s; };",
                          sema::error::ILLEGAL_REFERENCE_FIELD));
    CHECK(
        helpers::raised("const A = struct { a: [3]&i32 };", sema::error::ILLEGAL_REFERENCE_FIELD));
}

TEST_CASE("A reference element reached through a type parameter is reported where it was asked") {
    // Each is reported once, at the use the program wrote and not inside the generic
    helpers::expect_diagnostics(
        R"(
const List = fn(comptime T: type): type { return struct<'r> { items: []'r mut T = &.{} }; };
const Outer = fn(comptime T: type): type { return struct { inner: List(T) = .{} }; };
const pair = fn(comptime T: type, xs: [2]T): usize { return xs.len; };
pub const main = fn(): i32 {
    let mut x: i32 = 0;
    let direct: List(&i32) = .{};
    let nested: Outer(&mut i32) = .{};
    let n = pair(&mut i32, .{ &mut x, &mut x });
    _ = &direct;
    _ = &nested;
    return @intCast(i32, n);
};
)",
        sema::diagnostic{sema::error::ILLEGAL_REFERENCE_FIELD, std::pair{6UZ, 16UZ}},
        sema::diagnostic{sema::error::ILLEGAL_REFERENCE_FIELD, std::pair{7UZ, 16UZ}},
        sema::diagnostic{sema::error::ILLEGAL_REFERENCE_FIELD, std::pair{8UZ, 16UZ}});

    // A raw pointer is what a generic container of addresses holds
    helpers::expect_accepted(R"(
const List = fn(comptime T: type): type { return struct<'r> { items: []'r mut T = &.{} }; };
const gen = fn(comptime T: type, xs: [2]T): [2]T { return xs; };
const use = fn(): void {
    let mut x: i32 = 0;
    let held: List(^mut i32) = .{};
    let both = gen(^mut i32, .{ ^mut x, ^mut x });
    *both[0] = 1;
    _ = &held;
};
)");
}

TEST_CASE("Illegal index target") {
    helpers::expect_diagnostics("let mut a: u32 = undefined; const b = a[0];",
                                sema::diagnostic{sema::error::TYPE_MISMATCH, std::pair{0UZ, 39UZ}});
}

TEST_CASE("Illegal arrays dependent on incomplete types") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {sema::error::CYCLIC_DEPENDENCY, std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("const A = struct { a: [3]A, };", expected_diag(22));
    helpers::expect_diagnostics("const A = struct { a: [3]@This(), };", expected_diag(22));
    helpers::expect_diagnostics("const A = struct { a: @TypeOf([3]A), };", expected_diag(22));
    helpers::expect_diagnostics("const A = union(enum) { a: [1]A, };", expected_diag(27));
    helpers::expect_diagnostics("const A = union(enum) { a: @TypeOf([1]A), };", expected_diag(27));
    helpers::expect_diagnostics("const A = struct { a: auto = [_]A{}, };", expected_diag(22));
}

TEST_CASE("Dereferencing a slice needs a compile-time-known length") {
    helpers::expect_diagnostics(
        "const f = fn(s: []u8): [2]u8 { return *s; };",
        sema::diagnostic{sema::error::UNKNOWN_SLICE_LENGTH, std::pair{0UZ, 38UZ}});
    helpers::expect_diagnostics(
        "const f = fn(s: []u8, i: usize): [2]u8 { return *s[i..]; };",
        sema::diagnostic{sema::error::UNKNOWN_SLICE_LENGTH, std::pair{0UZ, 48UZ}});
}

TEST_CASE("Constant range bounds are checked against a known container length") {
    helpers::expect_diagnostics(
        "const f = fn(): void { let a: [4]u8 = .{ 1, 2, 3, 4 }; _ = a[1..9]; };",
        sema::diagnostic{sema::error::SLICE_OUT_OF_BOUNDS, std::pair{0UZ, 60UZ}});
    helpers::expect_diagnostics(
        "const f = fn(): void { let a: [4]u8 = .{ 1, 2, 3, 4 }; _ = a[0..2][0..=2]; };",
        sema::diagnostic{sema::error::SLICE_OUT_OF_BOUNDS, std::pair{0UZ, 66UZ}});
}

TEST_CASE("Copying into a slice range is checked statically") {
    constexpr std::string_view prefix{
        "const f = fn(): void { let mut a: [4]u8 = .{ 1, 2, 3, 4 }; "};
    const auto at{[&](usize col) { return std::pair{0UZ, prefix.size() + col}; }};
    const auto src{[&](std::string_view body) { return fmt::format("{}{} }};", prefix, body); }};

    SECTION("length mismatch") {
        helpers::expect_diagnostics(src("const b: [3]u8 = .{ 9, 8, 7 }; a[1..3] = b;"),
                                    sema::diagnostic{sema::error::SLICE_LENGTH_MISMATCH, at(32)});
    }
    SECTION("unknown destination length") {
        helpers::expect_diagnostics(
            src("let mut i: usize = 1; const b: [2]u8 = .{ 9, 8 }; a[i..] = b;"),
            sema::diagnostic{sema::error::UNKNOWN_SLICE_LENGTH, at(51)});
    }
    SECTION("unknown source length") {
        helpers::expect_diagnostics(src("let mut i: usize = 1; a[0..2] = a[i..];"),
                                    sema::diagnostic{sema::error::UNKNOWN_SLICE_LENGTH, at(23)});
    }
    SECTION("element type mismatch") {
        helpers::expect_diagnostics(src("const b: [2]i32 = .{ 9, 8 }; a[1..3] = b;"),
                                    sema::diagnostic{sema::error::TYPE_MISMATCH, at(30)});
    }
    SECTION("immutable destination") {
        helpers::expect_diagnostics(
            "const f = fn(): void { let a: [4]u8 = .{ 1, 2, 3, 4 }; a[1..3] = .{ 9, 8 }; };",
            sema::diagnostic{sema::error::ASSIGNMENT_TO_CONST, std::pair{0UZ, 56UZ}});
    }
    SECTION("compound assignment") {
        helpers::expect_diagnostics(src("a[1..3] += .{ 9, 8 };"),
                                    sema::diagnostic{sema::error::TYPE_MISMATCH, at(1)});
    }
}

namespace {

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

auto check_match(std::string_view text) -> void {
    const auto outcome{built_source(text)};
    CHECK(outcome.built);
}

} // namespace

TEST_CASE("An array a slice initializer names is sliced where it lives") {
    check_match(R"(
        let mut three: [3]i32 = .{ 1, 2, 3 };
        let mut five: [5]i32 = .{ 10, 20, 30, 40, 50 };
        pub const main = fn(): i32 {
            let view: []i32 = three[..];
            let writable: []mut i32 = five[..];
            writable[0] = 7;
            return view[1] + five[0];
        };
    )");
}

TEST_CASE("A value only compile time has can't be made of one that only runtime knows") {
    CHECK(helpers::raised("pub const f = fn(n: i32): i32 {"
                          "    let words: [2]comptime_int = .{ n, 4 };"
                          "    return words[1];"
                          "};",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised("const P = struct { a: comptime_int, b: i32, };"
                          "pub const f = fn(n: i32): i32 {"
                          "    let p: P = .{ .a = 1, .b = n };"
                          "    return p.a;"
                          "};",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised("pub const f = fn(): i32 {"
                          "    let words: [2]comptime_float = .{ 1, 2 };"
                          "    let first = words[0];"
                          "    return first[0];"
                          "};",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
