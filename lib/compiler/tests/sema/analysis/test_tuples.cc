#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The first error of kind `code` that analyzing `src` reports
[[nodiscard]] auto first_error(std::string_view                       src,
                               sema::error                            code,
                               const std::vector<helpers::mock_file>& imports = {})
    -> stdx::option<sema::diagnostic> {
    auto       found{helpers::analysis_diagnostics(src, imports)};
    const auto at{std::ranges::find_if(
        found.errors, [&](const sema::diagnostic& d) { return d.get_error() == code; })};
    if (at == found.errors.end()) { return stdx::none; }
    return *at;
}

// `body` as the statements of a `main` that returns 0
[[nodiscard]] auto in_main(std::string_view body) -> std::string {
    return fmt::format("pub const main = fn(): i32 {{\n{}\n    return 0;\n}};\n", body);
}

// Whether the tests of `source` all pass
[[nodiscard]] auto passes(std::string_view source) -> bool {
    return helpers::compile_and_run_tests(source) == 0;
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

constexpr std::string_view COUNT{R"(
pub const Count = interface {
    pub const count = fn(&self): usize;
};
)"};

} // namespace

TEST_CASE("a tuple type is one type wherever its elements are written") {
    CHECK(passes(R"(
const P = struct { i32, bool };
const take = fn(t: struct { i32, bool }): i32 { return t.0; };
test "identity" {
    @expect(P == struct { i32, bool });
    @expect(P != struct { i32, i32 });
    @expect(P != struct { bool, i32 });
    @expect(P != extern struct { i32, bool });
    @expect(struct { i32 } != i32);
    @expect(struct { struct { u8 } } == struct { struct { u8 } });
    let t: P = .{ 3, true };
    let u: struct { i32, bool } = t;
    let p: ^struct { i32, bool } = ^u;
    let r: &P = &t;
    @expect(take(u) == 3 and p.0 == 3 and r.1);
}
)"));
}

TEST_CASE("a tuple names itself by its elements") {
    CHECK(passes(std::string{SAME} + R"gh(
test "names" {
    @expect(same(@typeName(struct { i32, bool }), "struct { i32, bool }"));
    @expect(same(@typeName(extern struct { u8, f64 }), "extern struct { u8, f64 }"));
    @expect(same(@typeName(struct { []u8, struct { u8 } }), "struct { []u8, struct { u8 } }"));
    @expect(same(@typeName(@Tuple(&.{})), "@Tuple(&.{})"));
}
)gh"));
}

TEST_CASE("an untyped positional literal is a tuple of pack element types") {
    CHECK(passes(R"(
const id = fn(x: auto): @TypeOf(x) { return x; };
const pair = fn(): auto { return .{ 1, true }; };
const Ts = .{ i32, bool };
test "literal types" {
    let t = .{ 1, true, 2.5, "hi" };
    @expect(@TypeOf(t) == struct { i32, bool, f64, [2:0]u8 });
    @expect(@TypeOf(.{ 5_000_000_000, .{ 1 } }) == struct { i64, struct { i32 } });
    @expect(@TypeOf(id(.{ 1, 2 })) == struct { i32, i32 });
    @expect(@TypeOf(pair()) == struct { i32, bool });
    @expect(@TypeOf(Ts) == struct { type, type });
    @expect(@TypeOf(.{}) == @Tuple(&.{}));
    const x: Ts.0 = 3;
    const local = .{ u8, 4 };
    @expect(t.0 + x - @sizeOf(local.0) == 3);
}
)"));
}

TEST_CASE("a literal with a result type converts to it, and a tuple value to nothing else") {
    CHECK(passes(R"(
const S = struct { a: i32, b: i32 };
test "result types" {
    let a: [2]i32 = .{ 1, 2 };
    let s: S = .{ .a = 1, .b = 2 };
    let t: struct { i64, u8 } = .{ 1, 2 };
    let n: struct { struct { u8, u8 }, i64 } = .{ .{ 1, 2 }, 3 };
    @expect(a[0] + s.b + @as(i32, t.1) + @as(i32, n.0.1) == 7);
}
)"));

    const auto to_array{first_error(in_main("    let t: struct { i32, i32 } = .{ 1, 2 };\n"
                                            "    let a: [2]i32 = t;\n    _ = a;"),
                                    sema::error::TYPE_MISMATCH)};
    REQUIRE(to_array);
    CHECK(to_array->get_message() == "Cannot assign 'struct { i32, i32 }' to '[2]i32'");

    CHECK(first_error("const S = struct { a: i32, b: i32 };\n" +
                          in_main("    let t: struct { i32, i32 } = .{ 1, 2 };\n"
                                  "    let s: S = t;\n    _ = s;"),
                      sema::error::TYPE_MISMATCH));
    CHECK(first_error(in_main("    let t: struct { i32, bool } = .{ 1, true };\n"
                              "    let w: struct { i64, bool } = t;\n    _ = w;"),
                      sema::error::TYPE_MISMATCH));
}

TEST_CASE("a tuple literal lists one value per element, by position") {
    const auto arity{first_error(in_main("    let t: struct { i32, bool } = .{ 1 };\n    _ = t;"),
                                 sema::error::ARITY_MISMATCH)};
    REQUIRE(arity);
    CHECK(arity->get_message() == "Expected 2 tuple elements, found 1");

    const auto named{first_error(in_main("    let t: struct { i32 } = .{ .a = 1 };\n    _ = t;"),
                                 sema::error::TYPE_MISMATCH)};
    REQUIRE(named);
    CHECK(named->get_message() ==
          "A tuple is initialized by position, as in `.{ a, b }`, not by field names");
}

TEST_CASE("a tuple holding a type or an unplaced number only exists at compile time") {
    const auto held{first_error(in_main("    let bad = .{ i32 };\n    _ = bad;"),
                                sema::error::MUTABLE_TYPE_BINDING)};
    REQUIRE(held);
    CHECK(held->get_message() ==
          "a value of type 'struct { type }' holds 'type's and only exists at compile time, so it "
          "cannot be stored in a 'let' or 'let mut' binding; use 'const' instead");
}

TEST_CASE("tuple elements are read by index and follow the tuple's mutability") {
    CHECK(passes(R"(
test "access" {
    let mut t = .{ 1, 2, 3 };
    t.0 = 10;
    t[1] = 20;
    let r = &t;
    let s = t[1..];
    let u = t[..1];
    @expect(t.len == 3 and s.len == 2 and r.len == 3);
    @expect(@TypeOf(s) == struct { i32, i32 });
    @expect(@TypeOf(u) == struct { i32 });
    @expect(@TypeOf(t[1..=1]) == struct { i32 });
    @expect(@TypeOf(t[3..]) == @Tuple(&.{}));
    @expect(t.0 + t[1] + s.1 + r[2] + @field(t, "2") == 39);
}
)"));

    CHECK(first_error(in_main("    let t = .{ 1, 2 };\n    t.0 = 4;"),
                      sema::error::ASSIGNMENT_TO_CONST));
    CHECK(first_error(in_main("    let t = .{ 1, 2 };\n    t[1] = 4;"),
                      sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("a tuple index is a compile-time index in range") {
    const auto runtime{first_error(in_main("    let t = .{ 1, true };\n"
                                           "    let mut i: usize = 0;\n    i += 1;\n"
                                           "    _ = t[i];"),
                                   sema::error::TUPLE_INDEX_NOT_CONST)};
    REQUIRE(runtime);
    CHECK(runtime->get_message() ==
          "A tuple's elements differ in type, so its index must be known at compile time");

    const auto range{first_error(in_main("    let t = .{ 1, true };\n    _ = t[2];"),
                                 sema::error::TUPLE_INDEX_OUT_OF_RANGE)};
    REQUIRE(range);
    CHECK(range->get_message() == "Tuple index 2 is out of range for a tuple of 2 elements");

    CHECK(first_error(in_main("    let t = .{ 1, true };\n    _ = t[1..3];"),
                      sema::error::TUPLE_INDEX_OUT_OF_RANGE));
    CHECK(first_error(in_main("    let t = .{ 1, true };\n    _ = t.2;"),
                      sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("@typeInfo and @Struct round-trip a tuple") {
    CHECK(passes(std::string{SAME} + R"(
const P = struct { i32, bool };
const info = @typeInfo(P).struct;
test "reflection" {
    @expect(info.is_tuple and !info.is_extern and info.fields.len == 2);
    @expect(same(info.fields[1].name, "1"));
    @expect(info.fields[1].type == bool);
    @expect(@Struct(info) == P);
    @expect(@typeInfo(extern struct { u8 }).struct.is_extern);
    @expect(!@typeInfo(struct { a: i32 }).struct.is_tuple);
    @expect(@Struct(.{ .fields = &.{ .{ .name = "0", .type = u8 } }, .is_tuple = true }) ==
        struct { u8 });
}
)"));

    const auto named{first_error(R"(
const T = @Struct(.{ .fields = &.{ .{ .name = "x", .type = u8 } }, .is_tuple = true });
pub const main = fn(): i32 { const t: T = undefined; _ = t; return 0; };
)",
                                 sema::error::COMPTIME_EVALUATION_FAILED)};
    REQUIRE(named);
    CHECK(named->get_message() == "'@Struct': field 0 of a tuple is named '0', not 'x'");
}

TEST_CASE("@Tuple builds the tuple of a list of types") {
    CHECK(passes(R"(
const list: [3]type = .{ u8, u16, u32 };
const Listed = @Tuple(list[0..2]);
const Pair = fn(comptime A: type, comptime B: type): type { return @Tuple(&.{ A, B }); };
test "@Tuple" {
    @expect(@Tuple(&.{ i32, bool }) == struct { i32, bool });
    @expect(Listed == struct { u8, u16 });
    @expect(@Tuple(&.{}) == @TypeOf(.{}));
    @expect(Pair(u8, bool) == struct { u8, bool });
    @expect(struct { u8, Pair(i32, i32) } == struct { u8, struct { i32, i32 } });
}
)"));

    const auto element{first_error("const T = @Tuple(&.{ i32, 5 });\n" +
                                       in_main("    const t: T = undefined;\n    _ = t;"),
                                   sema::error::TYPE_MISMATCH)};
    CHECK(element);

    const auto runtime{first_error(R"(
pub const main = fn(): i32 {
    let mut n: usize = 1;
    n += 1;
    const T = @Tuple(@as([]type, &.{ i32, bool })[0..n]);
    _ = T;
    return 0;
};
)",
                                   sema::error::COMPTIME_EVALUATION_FAILED)};
    REQUIRE(runtime);
    CHECK(runtime->get_message() ==
          "'@Tuple': its element types must be a slice known at compile time");
}

TEST_CASE("a tuple's elements are storable types") {
    CHECK(first_error(in_main("    let t: struct { i32, noreturn } = undefined;\n    _ = t;"),
                      sema::error::TYPE_MISMATCH));
    CHECK(first_error(in_main("    let t: struct { i32, auto } = undefined;\n    _ = t;"),
                      sema::error::ILLEGAL_AUTO_USAGE));
    CHECK(first_error("const Node = struct { pair: struct { Node, i32 } };\n" +
                          in_main("    let n: Node = undefined;\n    _ = n;"),
                      sema::error::CYCLIC_DEPENDENCY));
    CHECK(passes(R"(
const Node = struct { next: ^struct { Node, i32 }, value: i32 };
test "indirect" {
    let n: Node = .{ .next = undefined, .value = 4 };
    @expect(n.value == 4);
}
)"));
}

TEST_CASE("a tuple is an impl target, fixed or with a trailing pack") {
    CHECK(passes(std::string{COUNT} + R"(
impl Count for struct { i32, i32 } {
    pub const count = fn(&self): usize { return 2; };
}
impl(Ts: type...) Count for struct { bool, Ts... } {
    pub const count = fn(&self): usize { return 1 + Ts.len; };
}
impl(T: type) Count for struct { u8, T } {
    pub const count = fn(&self): usize { return @sizeOf(T); };
}
test "impls" {
    let a: struct { i32, i32 } = .{ 1, 2 };
    let b = .{ true, 1, 2, 3 };
    let c: struct { u8, u64 } = .{ 1, 2 };
    let d: struct { bool } = .{ false };
    @expect(@implements(struct { bool, []u8 }, Count));
    @expect(!@implements(struct { i32 }, Count));
    @expect(!@implements(extern struct { i32, i32 }, Count));
    @expect(a.count() + b.count() + c.count() + d.count() == 15);
}
)"));
}

TEST_CASE("only its interface's module may implement an interface for a tuple") {
    const std::vector<helpers::mock_file> imports{{"count.gh", COUNT, "count"}};
    const auto                            elsewhere{first_error(R"(
import "count.gh" as count;
impl count.Count for struct { u8 } {
    pub const count = fn(&self): usize { return 1; };
}
pub const main = fn(): i32 {
    let t: struct { u8 } = .{ 1 };
    return @intCast(t.count());
};
)",
                                                                sema::error::ORPHAN_IMPL,
                                                                imports)};
    REQUIRE(elsewhere);
    CHECK(elsewhere->get_message() ==
          "An impl for a tuple is only allowed in the module that declares its interface; wrap "
          "the tuple in a named struct to implement it here");

    const auto inherent{first_error(R"(
impl struct { i32, i32 } {
    pub const sum = fn(&self): i32 { return self.0 + self.1; };
}
pub const main = fn(): i32 {
    let t: struct { i32, i32 } = .{ 1, 2 };
    return t.sum();
};
)",
                                    sema::error::ORPHAN_IMPL)};
    REQUIRE(inherent);
    CHECK(inherent->get_message() ==
          "A tuple can't have an inherent impl; declare a named struct that wraps it");
}

TEST_CASE("a tuple compares when every element does, and names the one that doesn't") {
    CHECK(passes(R"(
const Version = struct { i32, i32 };
test "comparison" {
    let a: Version = .{ 1, 4 };
    let b: Version = .{ 2, 0 };
    @expect(a < b and b >= a and a != b and a == .{ 1, 4 });
    @expect(.{ 1, true } == .{ 1, true } and .{ 1, 2 } < .{ 1, 3 });
    @expect(.{ 3, 1 }.cmp(.{ 2, 9 }) == .gt and a.max(b) == b);
}
)"));

    const auto equality{first_error("const Opaque = struct { x: i32 };\n" +
                                        in_main("    let t = .{ 1, Opaque{ .x = 1 } };\n"
                                                "    _ = t == t;"),
                                    sema::error::OPERATOR_TYPE_MISMATCH)};
    REQUIRE(equality);
    CHECK(equality->get_message() == "Operator '==' cannot be applied to types "
                                     "'struct { i32, Opaque }' and 'struct { i32, Opaque }'");
    REQUIRE(equality->get_notes().size() == 1);
    CHECK(equality->get_notes()[0].text ==
          "element 1 is a 'Opaque', which doesn't implement `std.cmp.PartialEquatable`");

    const auto ordering{first_error("const Opaque = struct { x: i32 };\n" +
                                        in_main("    let t = .{ Opaque{ .x = 1 }, 2 };\n"
                                                "    _ = t < t;"),
                                    sema::error::OPERATOR_TYPE_MISMATCH)};
    REQUIRE(ordering);
    REQUIRE(ordering->get_notes().size() == 1);
    CHECK(ordering->get_notes()[0].text ==
          "element 0 is a 'Opaque', which doesn't implement `std.cmp.PartialComparable`");
}

TEST_CASE("an extern tuple holds only what C can") {
    CHECK(first_error(in_main("    let t: extern struct { i32, &i32 } = undefined;\n    _ = t;"),
                      sema::error::ILLEGAL_REFERENCE_FIELD));
}

} // namespace ghoti::tests
