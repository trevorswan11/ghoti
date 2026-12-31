#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

// `@[derive(builtin.Add)]` and the rest, which work field by field
namespace ghoti::tests {

namespace {

// The message of the one error analyzing `source` reports, which has to be a `code`
[[nodiscard]] auto message(std::string_view source, sema::error code) -> std::string {
    const auto found{helpers::analysis_diagnostics(source)};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == code);
    return std::string{UNWRAP(found.errors[0].get_message())};
}

} // namespace

TEST_CASE("Every operator is derived field by field") {
    struct shape {
        std::string_view iface;
        std::string_view op;
        i32              expected;
    };
    // `{ 6, 3 }` and `{ 2, 1 }`, read back as `x * 10 + y`
    const auto [iface, op, expected] = GENERATE(shape{"Add", "+", 84},
                                                shape{"Sub", "-", 42},
                                                shape{"Mul", "*", 123},
                                                shape{"Div", "/", 33},
                                                shape{"Rem", "%", 0},
                                                shape{"BitAnd", "&", 21},
                                                shape{"BitOr", "|", 63},
                                                shape{"BitXor", "^", 42},
                                                shape{"Shl", "<<", 246},
                                                shape{"Shr", ">>", 11});
    CAPTURE(iface);
    CHECK(helpers::compile_and_run(fmt::format(
              R"(
@[derive(builtin.{0}, builtin.{0}Assign)] const V = struct {{ x: i32, y: i32 }};
pub const main = fn(): i32 {{
    let a: V = .{{ .x = 6, .y = 3 }};
    let b: V = .{{ .x = 2, .y = 1 }};
    let c = a {1} b;
    let mut d = a;
    d {1}= b;
    if (d.x != c.x or d.y != c.y) return 1;
    return c.x * 10 + c.y;
}};
)",
              iface,
              op)) == static_cast<u32>(expected));
}

TEST_CASE("The unary ones are too") {
    CHECK(helpers::compile_and_run(R"(
@[derive(builtin.Neg, builtin.BitNot)] const V = struct { x: i32, y: i32 };
pub const main = fn(): i32 {
    let a: V = .{ .x = -6, .y = -3 };
    let b = -a;
    let c = ~a;
    return b.x * 10 + b.y + c.x + c.y;
};
)") == 70);
}

TEST_CASE("A derive reaches nested, generic and local types") {
    CHECK(helpers::compile_and_run(R"(
@[derive(builtin.Add)] const Outer = struct { x: i32, inner: Vec(f32), lanes: @Vector(2, i32) };
@[derive(builtin.Add)] const Vec = fn(comptime T: type): type { return struct { x: T, y: T }; };
const local = fn(): i32 {
    @[derive(builtin.Add)] const L = struct { x: i32 };
    let l: L = .{ .x = 3 };
    return (l + l).x;
};
const known = Vec(i32){ .x = 1, .y = 2 } + .{ .x = 3, .y = 4 };
pub const main = fn(): i32 {
    let o: Outer = .{ .x = 3, .inner = .{ .x = 1.5, .y = 0 }, .lanes = .{ 1, 2 } };
    let p = o + o;
    return (p.x + @intFromFloat(i32, p.inner.x) + p.lanes[1]) * 10 + local() - known.x + known.y;
};
)") == 138);
}

TEST_CASE("A field named by a computed name is written at compile time too") {
    CHECK(helpers::compile_and_run(R"(
const V = struct { x: i32, y: i32 };
const set = fn(v: &mut V, k: i32): void {
    unroll for (@typeInfo(V).struct.fields) |field| { @field(v, field.name) += k; }
};
const made = fn(): i32 {
    let mut v: V = undefined;
    unroll for (@typeInfo(V).struct.fields, 0..) |field, i| { @field(v, field.name) = i + 1; }
    set(&mut v, 3);
    return v.x * 10 + v.y;
};
const known = made();
pub const main = fn(): i32 { return if (known == made()) known else 1; };
)") == 45);
}

TEST_CASE("Every field takes part, a skipped one included") {
    CHECK(helpers::compile_and_run(R"(
@[derive(builtin.Add)] const V = struct { @[mark(builtin.Skip)] x: i32 };
pub const main = fn(): i32 { let v: V = .{ .x = 3 }; return (v + v).x; };
)") == 6);
}

TEST_CASE("A derive that can't work says why") {
    CHECK(message(R"(
@[derive(builtin.Add)] const V = struct { x: i32, ok: bool };
pub const main = fn(): i32 { return 0; };
)",
                  sema::error::UNMET_BOUND) ==
          "`V` can't derive `Add(V)`: field `ok` is a 'bool', which doesn't implement `Add(bool)`");
    CHECK(message(R"(
@[derive(builtin.Neg)] const V = struct { x: u8 };
pub const main = fn(): i32 { return 0; };
)",
                  sema::error::UNMET_BOUND) ==
          "`V` can't derive `Neg`: field `x` is a 'u8', which doesn't implement it");
    const std::string_view kind{GENERATE("union(enum) { x: i32 }", "enum { x }")};
    CAPTURE(kind);
    CHECK(message(fmt::format("@[derive(builtin.Add)] const V = {};\n"
                              "pub const main = fn(): i32 {{ return 0; }};\n",
                              kind),
                  sema::error::UNMET_BOUND) ==
          "`V` can't derive `Add(V)`: an operator is derived field by field, which only a struct "
          "has");
}

TEST_CASE("An impl for another right side has to write its method") {
    const auto found{message(R"(
const V = struct { x: i32 };
impl builtin.Add(f32) for V {}
pub const main = fn(): i32 { let v: V = .{ .x = 3 }; return (v + 2.0).x; };
)",
                             sema::error::COMPILE_ERROR_REACHED)};
    CHECK(found == "builtin.V.add: the default `add` takes and gives a 'V'; write one for 'f32' "
                   "giving 'V'");
}

TEST_CASE("An empty impl works field by field too, and names a field that can't") {
    CHECK(helpers::compile_and_run(R"(
const V = struct { x: i32, y: i32 };
impl builtin.Add(V) for V {}
pub const main = fn(): i32 { let v: V = .{ .x = 1, .y = 2 }; let w = v + v; return w.x * 10 + w.y; };
)") == 24);
    const auto found{helpers::analysis_diagnostics(R"(
const V = struct { x: i32, ok: bool };
impl builtin.Add(V) for V {}
pub const main = fn(): i32 { let v: V = .{ .x = 1, .ok = true }; return (v + v).x; };
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(UNWRAP(found.errors[0].get_message())
              .ends_with("V.ok is a 'bool', which has no `add`; write `add` yourself"));
}

TEST_CASE("A field whose operator gives another type is refused, by name") {
    CHECK(message(R"(
const F = struct { x: i32 };
impl builtin.Add(F) for F {
    const Output = i32;
    pub const add = fn(&self, rhs: &F): i32 { return self.x + rhs.x; };
}
@[derive(builtin.Add)] const V = struct { f: F };
pub const main = fn(): i32 { return 0; };
)",
                  sema::error::UNMET_BOUND) ==
          "`V` can't derive `Add(V)`: field `f` is a 'F', whose `Add(F)` gives a 'i32' instead");
}

TEST_CASE("Another interface made from the type may be asked of a field as it is") {
    CHECK(helpers::compile_and_run(R"(
const I = fn(comptime T: type): type { return interface {}; };
impl I(V) for i32 {}
@[derive(I(V))] const V = struct { f: i32 };
pub const main = fn(): i32 { return if (@implements(V, I(V))) 1 else 0; };
)") == 1);
}

TEST_CASE("A flattened field is read by a computed name at compile time") {
    CHECK(helpers::compile_and_run(R"(
const In = struct { x: i32 };
const S = struct { @[flatten] inner: In, y: i32 };
const f = fn(): i32 {
    let mut v: S = .{ .inner = .{ .x = 4 }, .y = 1 };
    v.y = 2;
    let n = "x";
    return @field(v, n);
};
const known = f();
pub const main = fn(): i32 { return known; };
)") == 4);
}

} // namespace ghoti::tests
