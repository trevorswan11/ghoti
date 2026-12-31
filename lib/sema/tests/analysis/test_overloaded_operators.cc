#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

// Operators on a program's own types, through `builtin`'s `Add` and the rest
namespace ghoti::tests {

namespace {

constexpr std::string_view V{R"(
const V = struct {
    x: i32,
    y: i32,
    pub const of = fn(x: i32, y: i32): V { return .{ .x = x, .y = y }; };
};
impl builtin.Add(V) for V {
    pub const add = fn(&self, rhs: &V): V { return .of(self.x + rhs.x, self.y + rhs.y); };
}
impl builtin.Mul(i32) for V {
    pub const mul = fn(&self, rhs: &i32): V { return .of(self.x * *rhs, self.y * *rhs); };
}
impl builtin.Mul(V) for i32 {
    const Output = V;
    pub const mul = fn(&self, rhs: &V): V { return *rhs * *self; };
}
impl builtin.Neg for V { pub const neg = fn(&self): V { return .of(-self.x, -self.y); }; }
const n = fn(v: V): i32 { return v.x * 10 + v.y; };
)"};

// A type that counts how many of it are alive
constexpr std::string_view COUNTED{R"(
let mut live: i32 = 0;
const D = struct {
    x: i32,
    pub const of = fn(x: i32): D { live += 1; return .{ .x = x }; };
};
impl builtin.Drop for D { pub const drop = fn(&mut self): void { _ = self; live -= 1; }; }
impl builtin.Add(D) for D { pub const add = fn(&self, rhs: &D): D { return .of(self.x + rhs.x); }; }
impl builtin.Neg for D { pub const neg = fn(&self): D { return .of(-self.x); }; }
)"};

[[nodiscard]] auto program(std::string_view decls, std::string_view body) -> std::string {
    return fmt::format("{}\npub const main = fn(): i32 {{ {} }};\n", decls, body);
}

// The first note of the one error `source` has, which is about its operator
[[nodiscard]] auto note_of(std::string_view source) -> std::string {
    const auto found{helpers::analysis_diagnostics(source)};
    REQUIRE(found.errors.size() == 1);
    const auto& error{found.errors[0]};
    CHECK(error.get_error() == sema::error::OPERATOR_TYPE_MISMATCH);
    REQUIRE(error.get_notes().size() == 1);
    return std::string{error.get_notes().front().text};
}

} // namespace

TEST_CASE("Each operator calls the method of its own interface") {
    struct shape {
        std::string_view iface;
        std::string_view method;
        std::string_view op;
    };
    const auto [iface, method, op] = GENERATE(shape{"Add", "add", "+"},
                                              shape{"Sub", "sub", "-"},
                                              shape{"Mul", "mul", "*"},
                                              shape{"Div", "div", "/"},
                                              shape{"Rem", "rem", "%"},
                                              shape{"BitAnd", "bit_and", "&"},
                                              shape{"BitOr", "bit_or", "|"},
                                              shape{"BitXor", "bit_xor", "^"},
                                              shape{"Shl", "shl", "<<"},
                                              shape{"Shr", "shr", ">>"});
    CAPTURE(iface);
    CHECK(helpers::compile_and_run(fmt::format(
              R"(
const S = struct {{ a: i32 }};
impl builtin.{}(S) for S {{
    const Output = i32;
    pub const {} = fn(&self, rhs: &S): i32 {{ return self.a * 10 + rhs.a; }};
}}
const known = S{{ .a = 4 }} {} S{{ .a = 2 }};
pub const main = fn(): i32 {{
    let l: S = .{{ .a = 4 }};
    let r: S = .{{ .a = 2 }};
    return (l {} r) + known;
}};
)",
              iface,
              method,
              op,
              op)) == 84);
}

TEST_CASE("The unary operators call theirs") {
    CHECK(helpers::compile_and_run(R"(
const S = struct { a: i32 };
impl builtin.Neg for S { pub const neg = fn(&self): S { return .{ .a = -self.a }; }; }
impl builtin.BitNot for S {
    const Output = i32;
    pub const bit_not = fn(&self): i32 { return self.a * 2; };
}
pub const main = fn(): i32 { let s: S = .{ .a = 4 }; return (-s).a + ~s * 2; };
)") == 12);
}

TEST_CASE("The sides may be references, results, constants and items") {
    CHECK(helpers::compile_and_run(program(V,
                                           "let a = V.of(1, 2); let b = V.of(3, 4);"
                                           "let p = &a; let q = &b; return n(p + q);")) == 46);
    CHECK(helpers::compile_and_run(program(V, "let a = V.of(1, 2); return n(a + a * 2);")) == 36);
    CHECK(helpers::compile_and_run(
              program(V, "let a = [_]V{ V.of(1, 2), V.of(0, 2) }; return n(a[0] + a[1]);")) == 14);
    CHECK(helpers::compile_and_run(program(std::string{V} + "const c = V.of(1, 2) + V.of(3, 4);",
                                           "return n(c);")) == 46);
}

TEST_CASE("The left side runs before the right one") {
    CHECK(helpers::compile_and_run(program(std::string{V} +
                                               "let mut log: i32 = 0;"
                                               "const mk = fn(k: i32): V { log = log * 10 + k;"
                                               "return .of(k, 0); };",
                                           "let r = mk(2) + mk(1); _ = r; return log;")) == 21);
}

TEST_CASE("A literal is of the type the one impl that takes it has there") {
    const std::string_view sum{GENERATE("a * 2",
                                        "2 * a",
                                        "a + .{ .x = 1, .y = 2 }",
                                        ".{ .x = 1, .y = 2 } + a",
                                        "a + .of(1, 2)",
                                        ".of(1, 2) + a")};
    CAPTURE(sum);
    CHECK(helpers::compile_and_run(
              program(V, fmt::format("let a = V.of(1, 2); return n({});", sum))) == 24);
}

TEST_CASE("A call on the type left out picks the impl whose type has that function") {
    CHECK(helpers::compile_and_run(R"(
const Span = struct { n: i32, pub const long = fn(n: i32): Span { return .{ .n = n }; }; };
const Point = struct { n: i32, pub const at = fn(n: i32): Point { return .{ .n = n }; }; };
impl builtin.Sub(Span) for Point {
    pub const sub = fn(&self, rhs: &Span): Point { return .at(self.n - rhs.n); };
}
impl builtin.Sub(Point) for Point {
    const Output = Span;
    pub const sub = fn(&self, rhs: &Point): Span { return .long(self.n - rhs.n); };
}
pub const main = fn(): i32 {
    let mut p = Point.at(50);
    p -= .long(8);
    return p.n * 2 + (p - .at(40)).n + p.sub(.long(2)).n + p.sub(.at(41)).n;
};
)") == 127);
}

TEST_CASE("A generic type takes its scalar on either side") {
    CHECK(helpers::compile_and_run(R"(
const Vec = fn(comptime T: type): type { return struct { x: T, y: T }; };
impl(T: type) builtin.Mul(T) for Vec(T) {
    pub const mul = fn(&self, rhs: &T): Vec(T) { return .{ .x = self.x * *rhs, .y = self.y * *rhs }; };
}
impl(T: type) builtin.Mul(Vec(T)) for Vec(T) {
    const Output = T;
    pub const mul = fn(&self, rhs: &Vec(T)): T { return self.x * rhs.x + self.y * rhs.y; };
}
impl(T: type) builtin.Mul(Vec(T)) for T {
    const Output = Vec(T);
    pub const mul = fn(&self, rhs: &Vec(T)): Vec(T) { return *rhs * *self; };
}
pub const main = fn(): i32 {
    let v: Vec(f32) = .{ .x = 1.5, .y = 2 };
    let left = 2.0 * v;
    let right = v * 2;
    return @intFromFloat(left.x * 10.0 + right.y + v * v + 0.75);
};
)") == 41);
}

TEST_CASE("The interface's method runs, whatever the type calls its own") {
    CHECK(helpers::compile_and_run(R"(
const S = struct { a: i32, pub const add = fn(self, x: i32): i32 { return self.a - x; }; };
impl builtin.Add(i32) for S {
    const Output = i32;
    pub const add = fn(&self, rhs: &i32): i32 { return self.a + *rhs; };
}
pub const main = fn(): i32 { let s: S = .{ .a = 3 }; return (s + 2) * 10 + s.add(2); };
)") == 51);
}

TEST_CASE("An array is lent as the slice an impl takes") {
    CHECK(helpers::compile_and_run(R"(
const S = struct { a: usize };
impl builtin.Add([]u8) for S {
    const Output = usize;
    pub const add = fn(&self, rhs: &[]u8): usize { return self.a + rhs.len; };
}
pub const main = fn(): i32 { let s: S = .{ .a = 4 }; return @intCast(i32, s + "hello"); };
)") == 9);
}

TEST_CASE("Enums and unions take operators as structs do") {
    CHECK(helpers::compile_and_run(R"(
const E = enum { a, b, c };
impl builtin.BitOr(E) for E {
    const Output = i32;
    pub const bit_or = fn(&self, rhs: &E): i32 {
        return @intCast(i32, @backingInt(*self)) * 10 + @intCast(i32, @backingInt(*rhs));
    };
}
const U = union(enum) { up: i32, down: i32 };
impl builtin.Add(i32) for U {
    const Output = i32;
    pub const add = fn(&self, rhs: &i32): i32 {
        return match (*self) { .up(|v|) => v + *rhs, .down(|v|) => v - *rhs };
    };
}
pub const main = fn(): i32 {
    let e: E = .b;
    let u: U = .{ .up = 10 };
    return (e | .c) * 10 + (u + 4);
};
)") == 134);
}

TEST_CASE("An operator uses up neither side") {
    CHECK(helpers::compile_and_run(R"(
@[move_only] const L = struct { x: i32 };
impl builtin.Add(L) for L {
    const Output = i32;
    pub const add = fn(&self, rhs: &L): i32 { return self.x + rhs.x; };
}
pub const main = fn(): i32 {
    let a: L = .{ .x = 1 };
    let b: L = .{ .x = 2 };
    let items = [_]L{ .{ .x = 1 } };
    let p = &a;
    let sum = a + b;
    return sum + (p + b) + (items[0] + a) + a.x + b.x;
};
)") == 11);
}

TEST_CASE("Everything a chain of operators makes is dropped once") {
    const std::string_view body{
        GENERATE("let c = a + D.of(2) + a + D.of(2); out = c.x;",
                 "out = (a + a + a + a + a + a).x;",
                 "_ = a + a; out = (-(-(a + a + a) + -(a + a + a))).x;",
                 "let mut c = D.of(1); let d = &c; c = d + D.of(5); out = c.x;",
                 "out = twice(D.of(3)).x;",
                 "if ((a + a).x == 2) out = 6;")};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(
              program(std::string{COUNTED} + "const twice = fn(d: D): D { return d + d; };",
                      fmt::format("let mut out: i32 = 0; {{ let a = D.of(1); {} }}"
                                  "return out * 10 + live;",
                                  body))) == 60);
}

TEST_CASE("What an operator gives borrows what its method's result does") {
    const auto source{[](std::string_view held) {
        return program(R"(
@[move_only] const L = struct { x: i32 };
const W = struct<'r> { l: &'r L };
impl<'r> builtin.Add(L) for W<'r> {
    const Output = &'r L;
    pub const add = fn(&self, rhs: &L): &'r L { _ = rhs; return self.l; };
}
)",
                       fmt::format("let l: L = .{{ .x = 1 }}; let out = b: {{"
                                   "let k: L = .{{ .x = 5 }}; let w: W = .{{ .l = &{} }};"
                                   "break :b w + l; }}; return out.x;",
                                   held));
    }};
    CHECK(helpers::compile_and_run(source("l")) == 1);
    CHECK(helpers::raised(source("k"), sema::error::BORROW_OUTLIVED));
}

TEST_CASE("An operator nothing defines says what would") {
    CHECK(note_of(program(V, "let a = V.of(1, 2); return n(a - a);")) ==
          "add `impl std.ops.Sub(V) for V`");
    CHECK(note_of(program(V, "let a = V.of(1, 2); return n(~a);")) ==
          "add `impl std.ops.BitNot for V`");
    CHECK(note_of(program(V, "let a = V.of(1, 2); return n(a * a);")) ==
          "'V' defines it for 'i32' on the right");
    CHECK(note_of(program(V, "let a = V.of(1, 2); return n(a +% a);")) ==
          "only integers wrap or saturate; a type defines `+`");
}

TEST_CASE("Sides in the other order are never swapped, and the error says which is defined") {
    CHECK(note_of(R"(
const W = struct { x: i32 };
impl builtin.Mul(f32) for W { pub const mul = fn(&self, rhs: &f32): W { _ = rhs; return *self; }; }
pub const main = fn(): i32 { let w: W = .{ .x = 1 }; return (2.0 * w).x; };
)") == "it is defined for 'W' and 'f32' in that order; swap the two");
}

TEST_CASE("A literal two impls take is an error") {
    helpers::expect_diagnostics(
        R"(
const W = struct { x: i32 };
impl builtin.Mul(f32) for W { pub const mul = fn(&self, rhs: &f32): W { _ = rhs; return *self; }; }
impl builtin.Mul(f64) for W { pub const mul = fn(&self, rhs: &f64): W { _ = rhs; return *self; }; }
pub const main = fn(): i32 {
    let w: W = .{ .x = 1 };
    return (w * 2.0).x + (w * 2f32).x;
};
)",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{6UZ, 12UZ}});
}

TEST_CASE("A program's own interface keeps a method name the numbers have from the prelude") {
    CHECK(helpers::compile_and_run(R"(
const Tally = interface { pub const add = fn(&self, k: i32): i32; };
impl Tally for i32 { pub const add = fn(&self, k: i32): i32 { return *self * 10 + k; }; }
pub const main = fn(): i32 { let x: i32 = 4; return x.add(2) + builtin.Add(i32).add(x, 1); };
)") == 47);
}

TEST_CASE("A bounded body has the operators its bounds give") {
    CHECK(helpers::compile_and_run(program(V, R"(
    let a = V.of(1, 2);
    return n(twice(V, &a)) + twice(i32, &5) + n(scaled(V, &a)) + less(i32, 7);
};
const twice = fn(comptime T: type, a: &T): T where T: builtin.Add(T)(Output = T) { return a + a; };
const scaled = fn(comptime T: type, a: &T): T where T: builtin.Mul(i32)(Output = T) { return a * 2; };
const less = fn(comptime T: type, a: T): T where T: builtin.Neg(Output = T) { return -a;)")) == 51);
    // The left side can be a type of its own that a bound is on
    CHECK(helpers::compile_and_run(program(V, R"(
    return n(by(i32, .of(2, 1), 3));
};
const by = fn(comptime T: type, v: V, k: T): V where V: builtin.Mul(T)(Output = V) { return v * k;)")) ==
          63);
}

TEST_CASE("A generic type's operators can ask for its element's, on either side") {
    CHECK(helpers::compile_and_run(R"(
const Vec = fn(comptime T: type): type { return struct { x: T, y: T }; };
impl(T: type) builtin.Mul(T) for Vec(T) where T: builtin.Mul(T)(Output = T) {
    pub const mul = fn(&self, rhs: &T): Vec(T) { return .{ .x = self.x * rhs, .y = self.y * rhs }; };
}
impl(T: type) builtin.Mul(Vec(T)) for T where T: builtin.Mul(T)(Output = T) {
    const Output = Vec(T);
    pub const mul = fn(&self, rhs: &Vec(T)): Vec(T) { return rhs * self; };
}
pub const main = fn(): i32 {
    let v: Vec(i32) = .{ .x = 3, .y = 1 };
    let w = 2 * v;
    return w.x * 10 + w.y;
};
)") == 62);
}

TEST_CASE("An operator the bounds don't give names the bound to add") {
    const auto message{[](std::string_view bound, std::string_view body) {
        const auto found{helpers::analysis_diagnostics(fmt::format(
            "const f = fn(comptime T: type, a: &T, b: &T): void where T: {} {{ _ = b; _ = {}; }};\n"
            "pub const main = fn(): i32 {{ return 0; }};\n",
            bound,
            body))};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == sema::error::BODY_EXCEEDS_BOUNDS);
        return std::string{UNWRAP(found.errors[0].get_message())};
    }};
    CHECK(message("builtin.Add(T)", "a - b").ends_with("`-` needs 'Sub(T)(Output = T)'"));
    CHECK(message("builtin.Copy", "-a").ends_with("`-` needs 'Neg(Output = T)'"));
    CHECK(
        message("builtin.Add(T)", "a + 1").ends_with("and a literal, which no bound of it takes"));
}

TEST_CASE("The built-in numbers implement the operators they have") {
    CHECK(helpers::compile_and_run(R"(
const yes = fn(comptime ok: bool): i32 { return if (ok) 1 else 100; };
pub const main = fn(): i32 {
    return yes(@implements(u8, builtin.Add(u8))) + yes(@implements(f32, builtin.Rem(f32))) +
        yes(@implements(usize, builtin.Shl(usize))) + yes(@implements(i8, builtin.Neg)) +
        yes(@implements(@Vector(2, i32), builtin.BitAnd(@Vector(2, i32)))) +
        yes(!@implements(u8, builtin.Add(u32))) + yes(!@implements(u8, builtin.Neg)) +
        yes(!@implements(f32, builtin.BitOr(f32))) + yes(!@implements(bool, builtin.BitAnd(bool)));
};
)") == 9);
}

TEST_CASE("A literal on the left finds an impl however its interface is named") {
    CHECK(helpers::compile_and_run(R"(
const V = struct { x: i32 };
const I = builtin.Mul(V);
impl I for i32 {
    const Output = i32;
    pub const mul = fn(&self, rhs: &V): i32 { return *self * rhs.x; };
}
pub const main = fn(): i32 { let v: V = .{ .x = 3 }; return 2 * v * 10 + 2i32 * v; };
)") == 66);
    // One that can't be for this type is passed over, not reported
    CHECK(helpers::compile_and_run(R"(
const Show = interface { pub const s = fn(&self): i32; };
const Box = fn(comptime T: type): type where T: Show { return struct { v: T }; };
impl(T: type) builtin.Mul(T) for Box(T) where T: Show + builtin.Copy {
    pub const mul = fn(&self, rhs: &T): Box(T) { _ = rhs; return .{ .v = self.v }; };
}
const V = struct { x: i32 };
impl builtin.Mul(V) for i32 {
    const Output = i32;
    pub const mul = fn(&self, rhs: &V): i32 { return *self * rhs.x; };
}
pub const main = fn(): i32 { let v: V = .{ .x = 3 }; return 2 * v; };
)") == 6);
}

TEST_CASE("A literal on the left doesn't need an interface that is still being made") {
    CHECK(helpers::compile_and_run(R"(
const V = struct { x: i32 };
impl builtin.Mul(V) for i32 {
    const Output = i32;
    pub const mul = fn(&self, rhs: &V): i32 { return *self * rhs.x; };
}
const Mark = interface {};
const make = fn(): type { const v: V = .{ .x = 2 }; return if (2 * v == 4) Mark else builtin.Neg; };
const I = make();
const S = struct { a: i32 };
impl I for S {}
pub const main = fn(): i32 { const J = I; if comptime (@implements(S, J)) { return 7; } return 8; };
)") == 7);
}

TEST_CASE("A by-value receiver is what it was before an operator among the arguments ran") {
    CHECK(helpers::compile_and_run(R"(
const X = struct { v: i32, pub const f = fn(self, k: i32): i32 { return self.v + k; }; };
let mut x: X = .{ .v = 1 };
const A = struct { a: i32 };
impl builtin.Add(A) for A {
    const Output = i32;
    pub const add = fn(&self, rhs: &A): i32 { x.v = 9; return self.a + rhs.a; };
}
pub const main = fn(): i32 { let a: A = .{ .a = 0 }; return x.f(a + a) * 10 + x.v; };
)") == 19);
}

TEST_CASE("Each side's own type and its bound's `Output` decide in a bounded body") {
    const auto source{[](std::string_view rhs) {
        return fmt::format(R"(
const f = fn(comptime T: type, a: T): bool
    where T: builtin.Add(i32)(Output = T) + builtin.Add(f32)(Output = i32) {{
    return a + {} == 1;
}};
pub const main = fn(): i32 {{ return 0; }};
)",
                           rhs);
    }};
    helpers::expect_accepted(source("1f32"));
    CHECK(helpers::raised(source("1i32"), sema::error::BODY_EXCEEDS_BOUNDS));
}

TEST_CASE("A bound on a type of its own gives a body that type's operator") {
    CHECK(helpers::compile_and_run(R"(
const f = fn(comptime T: type, x: T): T where T: builtin.Copy, i32: builtin.Mul(T)(Output = T) {
    return 2i32 * x;
};
pub const main = fn(): i32 { return f(i32, 3); };
)") == 6);
}

TEST_CASE("A unary operator reads through a reference, as a binary one does") {
    CHECK(helpers::compile_and_run(R"(
const f = fn(comptime T: type, a: &T): T where T: builtin.Neg(Output = T) { return -a; };
pub const main = fn(): i32 {
    let x: i32 = -5;
    let p = &x;
    return f(i32, &x) * 10 + -p + ~p;
};
)") == 59);
}

} // namespace ghoti::tests
