#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

// `a += b` on a program's own types, by `AddAssign` or as `a = a + b`
namespace ghoti::tests {

namespace {

// `+=` adds twice and `+` once, so a result tells which of the two ran
constexpr std::string_view BOTH{R"(
const C = struct { x: i32, pub const of = fn(x: i32): C { return .{ .x = x }; }; };
impl builtin.AddAssign(C) for C {
    pub const add_assign = fn(&mut self, rhs: &C): void { self.x += rhs.x; self.x += rhs.x; };
}
impl builtin.Add(C) for C {
    pub const add = fn(&self, rhs: &C): C { return .of(self.x + rhs.x); };
}
impl builtin.MulAssign(i32) for C {
    pub const mul_assign = fn(&mut self, rhs: &i32): void { self.x *= *rhs; };
}
)"};

constexpr std::string_view ONLY_ADD{R"(
const V = struct { x: i32, pub const of = fn(x: i32): V { return .{ .x = x }; }; };
impl builtin.Add(V) for V { pub const add = fn(&self, rhs: &V): V { return .of(self.x + rhs.x); }; }
)"};

constexpr std::string_view MOVE_ONLY{R"(
@[move_only] const M = struct { x: i32, pub const of = fn(x: i32): M { return .{ .x = x }; }; };
impl builtin.AddAssign(M) for M {
    pub const add_assign = fn(&mut self, rhs: &M): void { self.x += rhs.x; };
}
)"};

constexpr std::string_view COUNTED{R"(
let mut live: i32 = 0;
const D = struct {
    x: i32,
    pub const of = fn(x: i32): D { live += 1; return .{ .x = x }; };
};
impl builtin.Drop for D { pub const drop = fn(&mut self): void { _ = self; live -= 1; }; }
impl builtin.Add(D) for D { pub const add = fn(&self, rhs: &D): D { return .of(self.x + rhs.x); }; }
impl builtin.SubAssign(D) for D {
    pub const sub_assign = fn(&mut self, rhs: &D): void { self.x -= rhs.x; };
}
)"};

[[nodiscard]] auto program(std::string_view decls, std::string_view body) -> std::string {
    return fmt::format("{}\npub const main = fn(): i32 {{ {} }};\n", decls, body);
}

} // namespace

TEST_CASE("A compound assignment changes its left side in place where an impl does") {
    struct shape {
        std::string_view iface;
        std::string_view method;
        std::string_view op;
    };
    const auto [iface, method, op] = GENERATE(shape{"AddAssign", "add_assign", "+="},
                                              shape{"SubAssign", "sub_assign", "-="},
                                              shape{"MulAssign", "mul_assign", "*="},
                                              shape{"DivAssign", "div_assign", "/="},
                                              shape{"RemAssign", "rem_assign", "%="},
                                              shape{"BitAndAssign", "bit_and_assign", "&="},
                                              shape{"BitOrAssign", "bit_or_assign", "|="},
                                              shape{"BitXorAssign", "bit_xor_assign", "^="},
                                              shape{"ShlAssign", "shl_assign", "<<="},
                                              shape{"ShrAssign", "shr_assign", ">>="});
    CAPTURE(iface);
    CHECK(helpers::compile_and_run(fmt::format(
              R"(
const S = struct {{ a: i32 }};
impl builtin.{}(S) for S {{
    pub const {} = fn(&mut self, rhs: &S): void {{ self.a = self.a * 10 + rhs.a; }};
}}
const known = b: {{ let mut s: S = .{{ .a = 1 }}; s {} S{{ .a = 2 }}; break :b s.a; }};
pub const main = fn(): i32 {{
    let mut s: S = .{{ .a = 4 }};
    s {} S{{ .a = 2 }};
    return s.a + known;
}};
)",
              iface,
              method,
              op,
              op)) == 54);
}

TEST_CASE("Any place takes one, and is worked out once") {
    const auto runs{[](std::string_view decls, std::string_view body) {
        return helpers::compile_and_run(program(std::string{BOTH} + std::string{decls}, body));
    }};
    CHECK(runs("", "let mut c = C.of(1); c += C.of(2); c *= 3; return c.x;") == 15);
    CHECK(runs("const W = struct { c: C, d: [2]C };",
               "let mut w: W = .{ .c = .of(1), .d = [_]C{ .of(1), .of(2) } };"
               "w.c += .of(1); w.d[1] *= 3; return w.c.x * 10 + w.d[1].x;") == 36);
    CHECK(runs("const f = fn(c: &mut C): void { c += .of(3); };",
               "let mut c = C.of(1); f(&mut c); return c.x;") == 7);
    CHECK(runs("",
               "let mut c = [_]C{ .of(1), .of(2) }; for (&mut c) |&mut x| { x *= 2; }"
               "return c[0].x + c[1].x;") == 6);
    CHECK(runs("let mut k: usize = 0; const next = fn(): usize { k += 1; return k - 1; };",
               "let mut a = [_]C{ .of(1), .of(2) }; a[next()] += .of(4); a[next()] *= 6;"
               "return a[0].x + a[1].x;") == 21);
}

TEST_CASE("Without such an impl it is the operator and then a store") {
    CHECK(helpers::compile_and_run(
              program(ONLY_ADD, "let mut a = V.of(1); a += .of(3); a += a; return a.x;")) == 8);
    CHECK(helpers::compile_and_run(program(
              std::string{ONLY_ADD} +
                  "let mut k: usize = 0; const next = fn(): usize { k += 1; return k - 1; };",
              "let mut a = [_]V{ .of(1), .of(2) }; a[next()] += .of(4); a[next()] += .of(6);"
              "return a[0].x * 10 + a[1].x;")) == 58);
}

TEST_CASE("A left side that is also the right one is copied first, or refused") {
    // Added twice, `1 + 1 + 1` where the right side stays what it was
    CHECK(helpers::compile_and_run(program(BOTH, "let mut c = C.of(1); c += c; return c.x;")) == 3);
    CHECK(helpers::compile_and_run(program(MOVE_ONLY,
                                           "let mut a = M.of(1); let b = M.of(2); a += b; a += b;"
                                           "return a.x + b.x;")) == 7);
    CHECK(helpers::raised(program(MOVE_ONLY, "let mut a = M.of(1); a += a; return a.x;"),
                          sema::error::MOVE_ONLY_COPY));
}

TEST_CASE("Two items of one array are told apart, and two that may be one are copied") {
    CHECK(helpers::compile_and_run(program(
              MOVE_ONLY, "let mut a = [_]M{ .of(1), .of(2) }; a[0] += a[1]; return a[0].x;")) == 3);
    CHECK(helpers::raised(
        program(MOVE_ONLY, "let mut a = [_]M{ .of(1), .of(2) }; a[0] += a[0]; return a[0].x;"),
        sema::error::MOVE_ONLY_COPY));
    CHECK(helpers::compile_and_run(
              program(std::string{BOTH} + "const f = fn(a: &mut [2]C, i: usize, j: usize): void"
                                          "{ a[i] += a[j]; };",
                      "let mut a = [_]C{ .of(1), .of(2) }; f(&mut a, 0, 0); return a[0].x;")) == 3);
}

TEST_CASE("What a compound assignment replaces is dropped once") {
    const std::string_view body{GENERATE(
        "let mut a = D.of(1); a += D.of(4); a += a; a -= D.of(6); out = a.x;",
        "let mut a = [_]D{ .of(1), .of(2) }; a[0] += a[1]; a[1] -= a[0]; out = a[0].x + 1;",
        "let mut a = D.of(2); let p = &mut a; p += D.of(2); out = a.x;")};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(
              COUNTED,
              fmt::format("let mut out: i32 = 0; {{ {} }} return out * 10 + live;", body))) == 40);
}

TEST_CASE("A packed field is read, computed and stored") {
    CHECK(helpers::compile_and_run(R"(
const B = packed struct { v: u4 };
impl builtin.Add(B) for B { pub const add = fn(&self, rhs: &B): B { return .{ .v = self.v + rhs.v }; }; }
impl builtin.AddAssign(B) for B { pub const add_assign = fn(&mut self, rhs: &B): void { self.v += rhs.v; }; }
const S = packed struct { a: u4, b: B };
pub const main = fn(): i32 {
    let mut s: S = .{ .a = 1, .b = .{ .v = 2 } };
    s.b += .{ .v = 3 };
    return @intCast(i32, s.b.v) * 10 + @intCast(i32, s.a);
};
)") == 51);
}

TEST_CASE("A bound gives a body either form") {
    const std::string_view bound{GENERATE("builtin.AddAssign(T)", "builtin.Add(T)(Output = T)")};
    CAPTURE(bound);
    CHECK(
        helpers::compile_and_run(fmt::format(
            "const f = fn(comptime T: type, a: &mut T, b: &T): void where T: {} {{ a += b; }};\n"
            "pub const main = fn(): i32 {{ let mut x: i32 = 5; f(i32, &mut x, &7); return x; }};\n",
            bound)) == 12);
}

TEST_CASE("One that can't work says why") {
    CHECK(helpers::raised(program(BOTH, "let c = C.of(2); c *= 3; return c.x;"),
                          sema::error::ASSIGNMENT_TO_CONST));

    const auto message{[](std::string_view source) {
        const auto found{helpers::analysis_diagnostics(source)};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == sema::error::OPERATOR_TYPE_MISMATCH);
        return std::string{UNWRAP(found.errors[0].get_message())};
    }};
    CHECK(message(program(ONLY_ADD, "let mut a = V.of(1); a -= a; return a.x;")) ==
          "Operator '-=' cannot be applied to types 'V' and 'V'");
    CHECK(message(R"(
const Q = struct { x: i32 };
impl builtin.Mul(Q) for Q {
    const Output = i32;
    pub const mul = fn(&self, rhs: &Q): i32 { return self.x * rhs.x; };
}
pub const main = fn(): i32 { let mut q: Q = .{ .x = 2 }; q *= q; return q.x; };
)") == "Operator '*=' can't store what `*` gives: 'Q' * 'Q' is a 'i32', not a 'Q'");
}

TEST_CASE("Each turn of an `unroll` decides for its own type") {
    CHECK(helpers::compile_and_run(R"(
const A = struct { x: i32 };
const B = struct { x: i32 };
impl builtin.AddAssign(A) for A { pub const add_assign = fn(&mut self, r: &A): void { self.x += r.x; }; }
impl builtin.Add(B) for B { pub const add = fn(&self, r: &B): B { return .{ .x = self.x + r.x }; }; }
pub const main = fn(): i32 {
    let mut s: i32 = 0;
    unroll for ([_]type{ A, B, A }) |T| { let mut v: T = .{ .x = 1 }; v += v; s += v.x; }
    return s;
};
)") == 6);
}

TEST_CASE("Nothing is changed in place through a view that only reads") {
    CHECK(
        helpers::raised(program(std::string{BOTH} + "const f = fn(a: &C, b: &C): void { a += b; };",
                                "let a = C.of(1); f(&a, &a); return a.x;"),
                        sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A union behind a reference is copied for `a += a`, not the reference") {
    CHECK(helpers::compile_and_run(R"(
const U = union(enum) { a: i32, b: i32 };
impl builtin.AddAssign(U) for U {
    pub const add_assign = fn(&mut self, r: &U): void {
        self = .{ .b = 9 };
        match (*r) { .a(|v|) => { self = .{ .b = v * 2 }; }, .b(_) => {} }
    };
}
const f = fn(a: &mut U): void { a += a; };
pub const main = fn(): i32 {
    let mut u: U = .{ .a = 3 };
    f(&mut u);
    return match (u) { .a(_) => 0, .b(|v|) => v };
};
)") == 6);
    CHECK(helpers::compile_and_run(
              program(std::string{BOTH} + "const f = fn(a: &mut C): void { a += a; };",
                      "let mut a = C.of(1); f(&mut a); return a.x;")) == 3);
}

TEST_CASE("A packed field uses `Add` before several `AddAssign`s are told apart") {
    CHECK(helpers::compile_and_run(R"(
const B = packed struct { v: u8 };
impl builtin.Add(u8) for B { pub const add = fn(&self, r: &u8): B { return .{ .v = self.v + *r }; }; }
impl builtin.AddAssign(u16) for B { pub const add_assign = fn(&mut self, r: &u16): void { _ = r; self.v = 1; }; }
impl builtin.AddAssign(u32) for B { pub const add_assign = fn(&mut self, r: &u32): void { _ = r; self.v = 1; }; }
const S = packed struct { a: u4, b: B };
pub const main = fn(): i32 {
    let mut s: S = .{ .a = 1, .b = .{ .v = 4 } };
    s.b += 1;
    return s.b.v;
};
)") == 5);
}

} // namespace ghoti::tests
