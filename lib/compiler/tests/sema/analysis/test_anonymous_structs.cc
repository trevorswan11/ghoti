#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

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

// Whether the tests of `source` all pass
[[nodiscard]] auto passes(std::string_view source) -> bool {
    return helpers::compile_and_run_tests(source) == 0;
}

// `body` as the statements of a `main` that returns 0
[[nodiscard]] auto in_main(std::string_view body) -> std::string {
    return fmt::format("pub const main = fn(): i32 {{\n{}\n    return 0;\n}};\n", body);
}

// A compile-time comparison of two strings, for sources that don't import `std`
constexpr std::string_view SAME{R"(
const same = fn(comptime a: []u8, comptime b: []u8): bool {
    if (a.len != b.len) return false;
    for (a, b) |x, y| {
        if (x != y) return false;
    }
    return true;
};
)"};

} // namespace

TEST_CASE("an untyped named literal has an anonymous struct type, one per ordered field list") {
    CHECK(passes(std::string{SAME} + R"gh(
const id = fn(x: auto): @TypeOf(x) { return x; };
const make = fn(): auto { return .{ .q = 3, .r = 2 }; };
const Config = .{ .name = "ghoti", .level = 3 };
test "identity" {
    let s = .{ .a = 1, .b = true };
    let t = .{ .a = 5, .b = false };
    let u = .{ .b = true, .a = 1 };
    @expect(@TypeOf(s) == @TypeOf(t));
    @expect(@TypeOf(s) != @TypeOf(u));
    @expect(@TypeOf(s) != @TypeOf(.{ .a = 1, .b = 2 }));
    @expect(@TypeOf(s) != struct { i32, bool });
    @expect(@TypeOf(id(.{ .x = 2.5 })) == @TypeOf(.{ .x = 0.5 }));
    @expect(@TypeOf(make()) == @TypeOf(.{ .q = 0, .r = 0 }));
    @expect(same(@typeName(@TypeOf(s)), ".{ .a: i32, .b: bool }"));
    @expect(same(@typeName(@TypeOf(.{ .inner = .{ .k = 1 }, .t = .{ 1, 2 } })),
        ".{ .inner: .{ .k: i32 }, .t: struct { i32, i32 } }"));
    @expect(Config.level == 3 and Config.name.len == 5);
    @expect(s.a + t.a + make().q == 9 and u.b);
}
)gh"));
}

TEST_CASE("an anonymous struct's fields are read, written and matched by name") {
    CHECK(passes(R"(
const Opt = union(enum) { some: i32, none: void };
test "fields" {
    let mut w = .{ .n = 1, .inner = .{ .k = 7 }, .held = Opt{ .some = 4 } };
    w.n += 1;
    w.inner.k = 9;
    let r = &w;
    @expect(w.n == 2 and r.inner.k == 9 and @field(w, "n") == 2);

    let .{ .|n|, .inner = .{ .k = |k| } } = w;
    @expect(n == 2 and k == 9);
    let picked = match (w) {
        .{ .n = 2, .held = .some(|v|) } => v,
        .{ .held = .none } => -1,
        _ => 0,
    };
    @expect(picked == 4);
    match (w) {
        .{ .n = |&mut count| } => count = 30,
    }
    @expect(w.n == 30);
}
)"));

    CHECK(first_error(in_main("    let s = .{ .a = 1 };\n    s.a = 2;"),
                      sema::error::ASSIGNMENT_TO_CONST));
    CHECK(first_error(in_main("    let s = .{ .a = 1 };\n    _ = s.b;"),
                      sema::error::UNDECLARED_IDENTIFIER));
    CHECK(first_error(in_main("    let s = .{ .a = 1 };\n    match (s) { .{ .b = _ } => {}, }"),
                      sema::error::UNKNOWN_FIELD));
}

TEST_CASE("an anonymous struct value converts to no named struct, and a literal as it always did") {
    CHECK(passes(R"(
const Named = struct { a: i32, b: bool };
test "literals" {
    let n: Named = .{ .a = 1, .b = true };
    let s = .{ .a = 1, .b = true };
    let t: @TypeOf(s) = .{ .a = 2, .b = false };
    @expect(n.a == s.a and t.a == 2);
}
)"));

    const auto value{first_error("const Named = struct { a: i32, b: bool };\n" +
                                     in_main("    let s = .{ .a = 1, .b = true };\n"
                                             "    let n: Named = s;\n    _ = n;"),
                                 sema::error::TYPE_MISMATCH)};
    REQUIRE(value);
    CHECK(value->get_message() == "Cannot assign '.{ .a: i32, .b: bool }' to 'Named'");

    const auto order{first_error(in_main("    let s = .{ .a = 1, .b = true };\n"
                                         "    let t: @TypeOf(.{ .b = true, .a = 1 }) = s;\n"
                                         "    _ = t;"),
                                 sema::error::TYPE_MISMATCH)};
    CHECK(order);
}

TEST_CASE("an anonymous struct names each field once, and only exists at compile time with types") {
    const auto twice{first_error(in_main("    let d = .{ .a = 1, .a = 2 };\n    _ = d;"),
                                 sema::error::DUPLICATE_FIELD)};
    REQUIRE(twice);
    CHECK(twice->get_message() == "Field 'a' is named twice");

    const auto held{first_error(in_main("    let x = .{ .t = i32 };\n    _ = x;"),
                                sema::error::MUTABLE_TYPE_BINDING)};
    REQUIRE(held);
    CHECK(held->get_message() ==
          "a value of type '.{ .t: type }' holds 'type's and only exists at compile time, so it "
          "cannot be stored in a 'let' or 'let mut' binding; use 'const' instead");

    CHECK(passes(R"(
const Types = .{ .key = u32, .value = bool };
test "types" {
    const k: Types.key = 7;
    @expect(k == 7 and Types.value == bool);
}
)"));
}

TEST_CASE("@typeInfo marks an anonymous struct, and @Struct builds one") {
    CHECK(passes(std::string{SAME} + R"(
test "reflection" {
    const S = @TypeOf(.{ .a = 1, .b = true });
    const info = @typeInfo(S).struct;
    @expect(info.is_anonymous and !info.is_tuple and info.fields.len == 2);
    @expect(same(info.fields[1].name, "b") and info.fields[1].is_pub);
    @expect(@Struct(info) == S);
    @expect(@Struct(.{ .fields = &.{ .{ .name = "a", .type = i32 }, .{ .name = "b", .type = bool } },
        .is_anonymous = true }) == S);
    @expect(@typeInfo(struct { i32 }).struct.is_anonymous);
    @expect(!@typeInfo(struct { a: i32 }).struct.is_anonymous);
}
)"));

    const auto layout{first_error(R"(
const T = @Struct(.{ .fields = &.{ .{ .name = "a", .type = u8 } }, .is_extern = true,
    .is_anonymous = true });
pub const main = fn(): i32 { const t: T = undefined; _ = t; return 0; };
)",
                                  sema::error::COMPTIME_EVALUATION_FAILED)};
    REQUIRE(layout);
    CHECK(layout->get_message() == "'@Struct': an anonymous struct can't be extern or packed");
}

TEST_CASE("an anonymous struct compares when its fields do, and takes no impl of its own") {
    CHECK(passes(R"(
test "comparison" {
    let a = .{ .major = 1, .minor = 4 };
    let b = .{ .major = 2, .minor = 0 };
    @expect(a < b and b >= a and a != b and a == .{ .major = 1, .minor = 4 });
    @expect(a.cmp(b) == .lt and a.max(b) == b);
    @expect(@implements(@TypeOf(a), builtin.Comparable));
    @expect(!@implements(@TypeOf(.{ .x = 1.5 }), builtin.Comparable));
    @expect(@implements(@TypeOf(.{ .x = 1.5 }), builtin.PartialComparable));
}
)"));

    const auto field{first_error("const Opaque = struct { x: i32 };\n" +
                                     in_main("    let s = .{ .id = 1, .held = Opaque{ .x = 1 } };\n"
                                             "    _ = s == s;"),
                                 sema::error::OPERATOR_TYPE_MISMATCH)};
    REQUIRE(field);
    REQUIRE(field->get_notes().size() == 1);
    CHECK(field->get_notes()[0].text ==
          "field 'held' is a 'Opaque', which doesn't implement `std.cmp.PartialEquatable`");

    const auto target{first_error(R"(
const Marker = interface { pub const mark = fn(&self): i32; };
impl Marker for @TypeOf(.{ .a = 1 }) {
    pub const mark = fn(&self): i32 { return self.a; };
}
pub const main = fn(): i32 {
    let s = .{ .a = 1 };
    return s.mark();
};
)",
                                  sema::error::ORPHAN_IMPL)};
    REQUIRE(target);
    CHECK(target->get_message() ==
          "An anonymous struct can't be an impl's target; declare a named struct with these "
          "fields");
}

TEST_CASE("a match on a written named list still matches each value where it lives") {
    CHECK(helpers::compile_and_run(R"(
const Opt = union(enum) { some: i32, none: void };

pub const main = fn(): i32 {
    let mut a: Opt = .{ .some = 1 };
    let mut b: Opt = .{ .some = 2 };
    match (.{ .left = a, .right = b }) {
        .{ .left = .some(|&mut x|), .right = .some(|&mut y|) } => { x += 10; y += 20; },
        _ => {},
    }
    let s = .{ .left = a, .right = b };
    return match (s) {
        .{ .left = .some(|x|), .right = .some(|y|) } => x + y - 33,
        .{ .right = .none } => 1,
        _ => 2,
    };
};
)") == 0);
}

} // namespace ghoti::tests
