#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

// What an interface with an argument and a result needs of impls, bounds and `dyn`
namespace ghoti::tests {

namespace {

constexpr std::string_view MUL{R"(
const Mul = fn(comptime R: type): type {
    return interface { Output: type; pub const mul = fn(&self, rhs: &R): Output; };
};
const Vec = fn(comptime T: type): type { return struct { x: T, y: T }; };
)"};

constexpr std::string_view NUMBER{R"(
const Number = interface : Mul(@This())(Output = @This()) { pub const zero = fn(): @This(); };
impl Number for i32 { pub const zero = fn(): i32 { return 0; }; }
)"};

constexpr std::string_view MUL_I32{R"(
impl Mul(i32) for i32 {
    const Output = i32;
    pub const mul = fn(&self, rhs: &i32): i32 { return *self * *rhs; };
}
)"};

constexpr std::string_view BY_SCALAR{R"(
impl(T: type) Mul(T) for Vec(T) {
    const Output = i32;
    pub const mul = fn(&self, rhs: &T): i32 { _ = self; _ = rhs; return 1; };
}
)"};

constexpr std::string_view BY_VEC{R"(
impl(T: type) Mul(Vec(T)) for Vec(T) {
    const Output = i32;
    pub const mul = fn(&self, rhs: &Vec(T)): i32 { _ = self; _ = rhs; return 2; };
}
)"};

[[nodiscard]] auto program(std::initializer_list<std::string_view> parts) -> std::string {
    std::string source{MUL};
    for (const auto part : parts) { source += part; }
    return source;
}

[[nodiscard]] auto main_of(std::string_view body) -> std::string {
    return fmt::format("pub const main = fn(): i32 {{ {} }};\n", body);
}

} // namespace

TEST_CASE("`@This()` in a requirement is the type that implements the interface") {
    CHECK(helpers::compile_and_run(program({NUMBER,
                                            MUL_I32,
                                            "const sq = fn(x: impl Number): @TypeOf(x) { return "
                                            "x.mul(x); };\n",
                                            main_of("let x: i32 = 5; return sq(x);")})) == 25);
}

TEST_CASE("A requirement naming `@This()` is asked of a generic type's own instance") {
    CHECK(helpers::compile_and_run(program({NUMBER,
                                            MUL_I32,
                                            R"(
impl(T: type) Mul(Vec(T)) for Vec(T) where T: Number {
    const Output = Vec(T);
    pub const mul = fn(&self, rhs: &Vec(T)): Vec(T) {
        return .{ .x = self.x.mul(rhs.x), .y = self.y.mul(rhs.y) };
    };
}
impl(T: type) Number for Vec(T) where T: Number {
    pub const zero = fn(): Vec(T) { return .{ .x = T.zero(), .y = T.zero() }; };
}
const sq = fn(x: impl Number): @TypeOf(x) { return x.mul(x); };
)",
                                            main_of("let v: Vec(i32) = .{ .x = 2, .y = 3 };"
                                                    "let w = sq(v); return w.x * 10 + w.y;")})) ==
          49);
}

TEST_CASE("A requirement naming `@This()` is reported where the type lacks it") {
    const auto main{main_of("return i32.zero();")};
    CHECK(helpers::raised(program({NUMBER, main}), sema::error::MISSING_REQUIRED_IMPL));
    // The right interface with another `Output` isn't what was asked for
    const auto other{helpers::analysis_diagnostics(program({NUMBER,
                                                            R"(
impl Mul(i32) for i32 {
    const Output = i64;
    pub const mul = fn(&self, rhs: &i32): i64 { return @as(i64, *self * *rhs); };
}
)",
                                                            main}))};
    REQUIRE(!other.errors.empty());
    CHECK(other.errors[0].get_error() == sema::error::MISSING_REQUIRED_IMPL);
    CHECK(UNWRAP(other.errors[0].get_message()).ends_with("but its `Output` is 'i64', not 'i32'"));
}

TEST_CASE("`@This()` in a requirement may be in an arm, or have to meet a bound") {
    const std::string_view required{
        GENERATE("Mul(if (true) @This() else i64)", "Bounded(@This())")};
    CAPTURE(required);
    CHECK(helpers::compile_and_run(fmt::format(
              R"({}
const Bounded = fn(comptime R: type): type where R: builtin.Equatable {{ return Mul(R); }};
const Own = interface : {}(Output = @This()) {{}};
{}
impl Own for i32 {{}}
const sq = fn(x: impl Own): @TypeOf(x) {{ return x.mul(x); }};
pub const main = fn(): i32 {{ let x: i32 = 5; return sq(x); }};
)",
              MUL,
              required,
              MUL_I32)) == 25);
}

TEST_CASE("A type that a requirement can't be made for doesn't implement the interface") {
    constexpr std::string_view OWN{R"(
const Bounded = fn(comptime R: type): type where R: builtin.Equatable { return interface {}; };
const Own = interface : Bounded(@This()) {};
)"};
    CHECK(helpers::compile_and_run(std::string{OWN} + R"(
pub const main = fn(): i32 { if comptime (@implements(f64, Own)) { return 1; } return 3; };
)") == 3);
    // A bound says which one is missing, and an impl what it asks for
    const auto bound{helpers::analysis_diagnostics(std::string{OWN} + R"(
const f = fn(comptime T: type): i32 where T: !Own { _ = T; return 3; };
pub const main = fn(): i32 { return f(f64); };
)")};
    REQUIRE(bound.errors.size() == 1);
    CHECK(UNWRAP(bound.errors[0].get_message()) == "'f' requires 'f64: !Own'");
    const auto impl{helpers::analysis_diagnostics(std::string{OWN} + R"(
const Q = struct { x: f64 };
impl Own for Q {}
pub const main = fn(): i32 { if comptime (@implements(Q, Own)) { return 1; } return 3; };
)")};
    REQUIRE(impl.errors.size() == 1);
    CHECK(UNWRAP(impl.errors[0].get_message()) == "'Bounded' requires 'Q: Equatable'");
}

TEST_CASE("A requirement made for the implementing type has to be an interface too") {
    const auto found{helpers::analysis_diagnostics(R"(
const S = struct { a: i32 };
const Made = fn(comptime R: type): type where R: builtin.Copy { return S; };
const Own = interface : Made(@This()) {};
impl Own for i32 {}
pub const main = fn(): i32 { if comptime (@implements(i32, Own)) { return 1; } return 0; };
)")};
    REQUIRE(!found.errors.empty());
    CHECK(found.errors[0].get_error() == sema::error::TYPE_MISMATCH);
    CHECK(UNWRAP(found.errors[0].get_message()) ==
          "`S` is not an interface; an interface can only require interfaces");
}

TEST_CASE("An impl or a derive binds what an interface it brings along was asked to bind") {
    constexpr std::string_view SOURCE{R"(
const Source = interface { Out: type = i32; pub const get = fn(&self): Out; };
impl Source for i32 { const Out = i64; pub const get = fn(&self): i64 { return 1; }; }
)"};
    CHECK(helpers::raised(std::string{SOURCE} + R"(
const Count = interface : Source(Out = i64) { pub const c = fn(&self): i32 { return 1; }; };
impl Count for i32 {}
@[derive(Count)] const S = struct { a: i32 };
impl Source for S { const Out = i32; pub const get = fn(&self): i32 { return self.a; }; }
pub const main = fn(): i32 { let s: S = .{ .a = 7 }; return s.c(); };
)",
                          sema::error::MISSING_REQUIRED_IMPL));
    // A `dyn` calls it as its default says, which this impl doesn't have
    CHECK(helpers::raised(std::string{SOURCE} + R"(
const Count = interface : Source { pub const c = fn(&self): i32 { return 1; }; };
impl Count for i32 {}
pub const main = fn(): i32 { let s: i32 = 7; let d: &dyn Count = &s; return d.get(); };
)",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("An interface whose requirement names `@This()` has no `dyn`") {
    CHECK(helpers::raised(program({NUMBER,
                                   MUL_I32,
                                   main_of("let x: i32 = 5; let d: &dyn Number = &x; _ = d; "
                                           "return 0;")}),
                          sema::error::DYN_BY_VALUE_SELF));
}

TEST_CASE("A requirement binding an associated type gives it to the `dyn` it upcasts to") {
    CHECK(helpers::compile_and_run(R"(
const Source = interface { Out: type; pub const get = fn(&self): Out; };
const Count = interface : Source(Out = i32) {
    pub const next = fn(&self): i32 { return self.get() + 1; };
};
const S = struct { a: i32 };
impl Source for S { const Out = i32; pub const get = fn(&self): i32 { return self.a; }; }
impl Count for S {}
pub const main = fn(): i32 {
    let s: S = .{ .a = 4 };
    let d: &dyn Count = &s;
    let e: &dyn Source(Out = i32) = d;
    return d.next() * 10 + e.get() + d.get();
};
)") == 58);
}

TEST_CASE("No type holds itself, so impls for `T` and for `Vec(T)` don't meet") {
    CHECK(helpers::compile_and_run(
              program({BY_SCALAR,
                       BY_VEC,
                       main_of("let v: Vec(i32) = .{ .x = 1, .y = 2 }; let k: i32 = 5;"
                               "let w: Vec(Vec(i32)) = .{ .x = v, .y = v };"
                               "return v.mul(v) * 100 + v.mul(k) * 10 + w.mul(v);")})) == 211);

    // `i32` is a `T`, so these two do
    CHECK(helpers::raised(program({BY_SCALAR,
                                   R"(
impl(T: type) Mul(i32) for Vec(T) {
    const Output = i32;
    pub const mul = fn(&self, rhs: &i32): i32 { _ = self; _ = rhs; return 3; };
}
)",
                                   main_of("return 0;")}),
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE("A literal lent to a `&T` picks the one impl whose `T` it fits") {
    const auto call{[](std::string_view arg) {
        return program({BY_SCALAR,
                        BY_VEC,
                        main_of(fmt::format("let v: Vec(f32) = .{{ .x = 1, .y = 2 }};"
                                            "return v.mul({});",
                                            arg))});
    }};
    CHECK(helpers::compile_and_run(call("2.5")) == 1);
    CHECK(helpers::compile_and_run(call("2")) == 1);
    CHECK(helpers::compile_and_run(call(".{ .x = 1, .y = 2 }")) == 2);
    CHECK(helpers::raised(call("true"), sema::error::TYPE_MISMATCH));
}

TEST_CASE("An impl for every type may be where what it makes from the type is declared") {
    const std::vector<helpers::mock_file> declares_mul{{.path = "mul.gh", .source = R"(
pub const Mul = fn(comptime R: type): type {
    return interface { Output: type; pub const mul = fn(&self, rhs: &R): Output; };
};
)"}};
    const auto                            scalar_by{[](std::string_view rhs) {
        return fmt::format(R"(
import "mul.gh" as mul;
const Vec = fn(comptime T: type): type {{ return struct {{ x: T, y: T }}; }};
const Mine = struct {{ x: i32 }};
impl(T: type) mul.Mul({0}) for T {{
    const Output = i32;
    pub const mul = fn(&self, rhs: &{0}): i32 {{ _ = self; _ = rhs; return 4; }};
}}
pub const main = fn(): i32 {{
    const Rhs = fn(comptime T: type): type {{ return {0}; }};
    let v: Rhs(i32) = .{{ .x = 1{1} }};
    let k: i32 = 5;
    return k.mul(v);
}};
)",
                           rhs,
                           rhs == "Mine" ? "" : ", .y = 2");
    }};
    CHECK(helpers::compile_and_run(scalar_by("Vec(T)"), declares_mul) == 4);

    // `Mine` isn't made from `T`, so any module with a type of its own could write the same
    const auto found{helpers::analysis_diagnostics(scalar_by("Mine"), declares_mul)};
    CHECK(std::ranges::any_of(
        found.errors, [](const auto& d) { return d.get_error() == sema::error::ORPHAN_IMPL; }));

    // Nor does another module's constructor around it, which that module could write too
    auto declares_both{declares_mul};
    declares_both.emplace_back<helpers::mock_file>(
        {.path   = "wrap.gh",
         .source = "pub const Wrap = fn(comptime T: type): type { return struct { x: T }; };\n"});
    const auto wrapped{helpers::analysis_diagnostics(R"(
import "mul.gh" as mul;
import "wrap.gh" as wrap;
const Vec = fn(comptime T: type): type { return struct { x: T }; };
impl(T: type) mul.Mul(wrap.Wrap(Vec(T))) for T {
    const Output = i32;
    pub const mul = fn(&self, rhs: &wrap.Wrap(Vec(T))): i32 { _ = self; _ = rhs; return 4; };
}
pub const main = fn(): i32 {
    let v: wrap.Wrap(Vec(i32)) = .{ .x = .{ .x = 1 } };
    let k: i32 = 5;
    return k.mul(v);
};
)",
                                                     declares_both)};
    CHECK(std::ranges::any_of(
        wrapped.errors, [](const auto& d) { return d.get_error() == sema::error::ORPHAN_IMPL; }));
}

TEST_CASE("A method called through a `dyn` borrows a literal for a reference") {
    constexpr std::string_view BY_F32{R"(
impl Mul(f32) for Vec(f32) {
    const Output = f32;
    pub const mul = fn(&self, rhs: &f32): f32 { return self.x * *rhs; };
}
)"};
    const auto                 call{[&](std::string_view arg) {
        return program({BY_F32,
                        main_of(fmt::format("let v: Vec(f32) = .{{ .x = 1.5, .y = 2 }};"
                                            "let d: &dyn Mul(f32)(Output = f32) = &v;"
                                            "return @intFromFloat(d.mul({}));",
                                            arg))});
    }};
    CHECK(helpers::compile_and_run(call("4.0")) == 6);
    CHECK(helpers::raised(call("\"four\""), sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
