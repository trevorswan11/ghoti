#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

// A type's own method and an interface's may share a name when their signatures differ (#1558)
namespace ghoti::tests {

namespace {

// `A`'s own `f` gives 1, and the one `I` asks for gives 10 more than its argument
constexpr std::string_view BOTH{R"(
const I = interface {
    pub const f = fn(&self, k: i32): i32;
    pub const twice = fn(&self): i32 { return self.f(1) * 2; };
};
const A = struct { a: i32, pub const f = fn(&self): i32 { return self.a; }; };
impl I for A { pub const f = fn(&self, k: i32): i32 { return self.f() * 10 + k; }; }
)"};

[[nodiscard]] auto run(std::string_view prelude, std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{prelude} + std::string{body});
}

// `code` of the one error of that kind, whose first note is at `line` of the source
auto check_noted(std::string_view source, sema::error code, usize line) -> void {
    const auto                           found{helpers::analysis_diagnostics(source)};
    std::vector<const sema::diagnostic*> of_code;
    for (const auto& d : found.errors) {
        if (d.get_error() == code) { of_code.emplace_back(&d); }
    }
    REQUIRE(of_code.size() == 1);
    REQUIRE_FALSE(of_code.front()->get_notes().empty());
    const auto& at{of_code.front()->get_notes().front().at};
    REQUIRE(at);
    CHECK(at->span.start.line == line);
}

} // namespace

TEST_CASE("Each call reaches the method its receiver asks for") {
    // The type's own on a concrete value, through the type, a pointer and an unbounded generic
    CHECK(run(BOTH, "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f(); };") == 1);
    CHECK(run(BOTH, "pub const main = fn(): i32 { let a = A{ .a = 1 }; return A.f(&a); };") == 1);
    CHECK(run(BOTH,
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; let p = ^a; "
              "return p.f(); };") == 1);
    CHECK(run(BOTH,
              "const g = fn(x: &auto): i32 { return x.f(); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(&a); };") == 1);

    // The interface's by its name, through a bound and through a `dyn`
    CHECK(run(BOTH, "pub const main = fn(): i32 { let a = A{ .a = 1 }; return I.f(&a, 3); };") ==
          13);
    CHECK(run(BOTH,
              "const g = fn(x: &impl I): i32 { return x.f(4); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(&a); };") == 14);
    CHECK(run(BOTH,
              "const g = fn(comptime T: type, x: &T): i32 where T: I { return T.f(x, 5); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(A, &a); };") == 15);
    CHECK(run(BOTH,
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; let d: &dyn I = &a; "
              "return d.f(6); };") == 16);

    // A default body calls the interface's, and a written impl above called the type's own
    CHECK(run(BOTH, "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.twice(); };") ==
          22);
}

TEST_CASE("The methods may share a name on any kind of type") {
    const auto type{GENERATE(
        std::string_view{"const A = union(enum) { n: i32, "
                         "pub const f = fn(&self): i32 { return 1; }; };"
                         "const make = fn(): A { return .{ .n = 1 }; };"},
        std::string_view{"const A = enum { one, pub const f = fn(&self): i32 { return 1; }; };"
                         "const make = fn(): A { return .one; };"},
        std::string_view{"const Box = fn(comptime T: type): type { return struct { v: T, "
                         "pub const f = fn(&self): i32 { return 1; }; }; };"
                         "const A = Box(u8);"
                         "const make = fn(): A { return .{ .v = 1 }; };"})};
    CHECK(run(R"(
const I = interface { pub const f = fn(&self, k: i32): i32; };
const g = fn(x: &impl I): i32 { return x.f(2); };
pub const main = fn(): i32 { let a = make(); return a.f() * 100 + g(&a); };
)",
              std::string{type} + "impl I for A { pub const f = fn(&self, k: i32): i32 { return "
                                  "self.f() + k; }; }") == 103);
}

TEST_CASE("An inherent impl's method is the type's own, in any order") {
    constexpr std::string_view inherent{
        "impl A { pub const f = fn(&self): i32 { return self.a; }; }"};
    constexpr std::string_view given{
        "impl I for A { pub const f = fn(&self, k: i32): i32 { return self.f() * 10 + k; }; }"};
    const bool first{GENERATE(true, false)};
    CHECK(run(fmt::format("const I = interface {{ pub const f = fn(&self, k: i32): i32; }};"
                          "const A = struct {{ a: i32 }};{}{}",
                          first ? inherent : given,
                          first ? given : inherent),
              "const g = fn(x: &impl I): i32 { return x.f(2); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f() * 100 + g(&a); };") ==
          112);
}

TEST_CASE("Methods differ by any part of a signature an impl is checked for") {
    const auto own{GENERATE(std::string_view{"fn(&self): i32 { return 1; }"},
                            std::string_view{"fn(&self, k: u8): i32 { return @as(i32, k); }"},
                            std::string_view{"fn(&self, _: i32): bool { return true; }"},
                            std::string_view{"fn(&mut self, _: i32): i32 { return 1; }"},
                            std::string_view{"fn(k: i32): i32 { return k; }"})};
    helpers::expect_accepted(fmt::format(R"(
const I = interface {{ pub const f = fn(&self, k: i32): i32; }};
const A = struct {{ a: i32, pub const f = {}; }};
impl I for A {{ pub const f = fn(&self, k: i32): i32 {{ return self.a + k; }}; }}
)",
                                         own));
}

TEST_CASE("One signature written twice is still a duplicate") {
    const auto source{
        GENERATE(std::string_view{R"(
const I = interface { pub const f = fn(&self, k: i32): i32; };
const A = struct { a: i32, pub const f = fn(&self, k: i32): i32 { return k; }; };
impl I for A { pub const f = fn(&self, k: i32): i32 { return k; }; }
)"},
                 // One that asks less of its receiver would meet the interface too
                 std::string_view{R"(
const I = interface { pub const f = fn(&mut self): i32; };
const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
impl I for A { pub const f = fn(&mut self): i32 { return 1; }; }
)"},
                 // A signature that asks about the interface while the impl is being checked
                 std::string_view{R"(
const I = interface { pub const f = fn(&self): i32; };
const Out = fn(comptime T: type): type where T: I { return i32; };
const A = struct { a: i32, pub const f = fn(&self): Out(A) { return 1; }; };
impl I for A { pub const f = fn(&self): i32 { return 1; }; }
pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f(); };
)"},
                 // A constant is no method, so it can't share the name
                 std::string_view{R"(
const I = interface { pub const f = fn(&self): i32; };
const A = struct { a: i32, pub const f: i32 = 4; };
impl I for A { pub const f = fn(&self): i32 { return 1; }; }
)"})};
    CHECK(helpers::raised(source, sema::error::DUPLICATE_MEMBER));
}

TEST_CASE("A type's own methods meet an interface ahead of a blanket impl's") {
    constexpr std::string_view given{R"(
const I = interface { const K: i32 = 10; pub const f = fn(&self): i32; };
impl(T: type) I for T { const K: i32 = 20; pub const f = fn(&self): i32 { return 2; }; }
const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
const E = enum { x, y, pub const f = fn(&self): i32 { return 3; }; };
const G = fn(comptime T: type): type {
    return struct { v: T, pub const f = fn(&self): i32 { return 4; }; };
};
const g = fn(x: &impl I): i32 { return x.f(); };
)"};
    const auto                 of{[&](std::string_view value) {
        return run(given, fmt::format("pub const main = fn(): i32 {{ {} }};", value));
    }};
    // Called plainly, by the interface's name, through a bound and through a `dyn`
    CHECK(of("let a = A{ .a = 1 }; return a.f() * 100 + I.f(&a) * 10 + g(&a);") == 111);
    CHECK(of("let a = A{ .a = 1 }; let d: &dyn I = &a; return d.f();") == 1);
    CHECK(of("let e: E = .y; return e.f() * 10 + g(&e);") == 33);
    CHECK(of("let v = G(u8){ .v = 1 }; return v.f() * 10 + g(&v);") == 44);
    // The impl gives way whole, so the interface's own defaults stand
    CHECK(of("return A.K + i32.K;") == 30);
    CHECK(of("let n: i32 = 0; return I.f(&n);") == 2);
}

TEST_CASE("A type's own methods meet an interface only when all of them fit") {
    // One of the two methods isn't enough, so the blanket impl writes `f` twice
    CHECK(helpers::raised(R"(
const I = interface { pub const f = fn(&self): i32; pub const g = fn(&self): i32; };
const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
impl(T: type) I for T {
    pub const f = fn(&self): i32 { return 2; };
    pub const g = fn(&self): i32 { return 3; };
}
pub const main = fn(): i32 { let a = A{ .a = 1 }; return I.f(&a); };
)",
                          sema::error::DUPLICATE_MEMBER));
    // Nor is a method alone, on a type the blanket impl doesn't cover
    CHECK(helpers::raised(R"(
const I = interface { pub const f = fn(&self): i32; };
@[move_only] const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
impl(T: type) I for T where T: builtin.Copy { pub const f = fn(&self): i32 { return 2; }; }
const g = fn(x: &impl I): i32 { return x.f(); };
pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(&a); };
)",
                          sema::error::UNSATISFIED_BOUND));
}

TEST_CASE("A blanket impl leaves a type its own method of another signature") {
    CHECK(run(R"(
const I = interface { pub const f = fn(&self, k: i32): i32; };
const Base = interface { pub const base = fn(&self): i32; };
const A = struct { a: i32, pub const f = fn(&self): i32 { return 1; }; };
impl Base for A { pub const base = fn(&self): i32 { return 5; }; }
impl(T: type) I for T where T: Base {
    pub const f = fn(&self, k: i32): i32 { return self.base() + k; };
}
)",
              "const g = fn(x: &impl I): i32 { return x.f(3); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f() * 100 + g(&a); };") ==
          108);
}

TEST_CASE("A type's own method doesn't take the interface's default arguments") {
    constexpr std::string_view source{R"(
const I = interface { pub const f = fn(&self, k: i32 = 3): i32; };
const A = struct { a: i32, pub const f = fn(&self, x: i32, y: i32, z: i32): i32 { return 1; }; };
impl I for A { pub const f = fn(&self, k: i32): i32 { return k; }; }
)"};
    CHECK(helpers::raised(std::string{source} +
                              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f(); };",
                          sema::error::ARITY_MISMATCH));
    CHECK(run(source,
              "const g = fn(x: &impl I): i32 { return x.f(); };"
              "pub const main = fn(): i32 { let a = A{ .a = 1 }; return g(&a) + I.f(&a); };") == 6);
}

TEST_CASE("Each method takes its receiver its own way") {
    // The type's own uses the value up, and the interface's only borrows it
    constexpr std::string_view source{R"(
const I = interface { pub const take = fn(&self, k: i32): i32; };
@[move_only] const A = struct { a: i32, pub const take = fn(self): i32 { return self.a; }; };
impl I for A { pub const take = fn(&self, k: i32): i32 { return self.a + k; }; }
)"};
    CHECK(run(source, R"(
const g = fn(x: &impl I): i32 { return x.take(1) + x.take(2); };
pub const main = fn(): i32 {
    let a = A{ .a = 1 };
    let borrowed = g(&a) + I.take(&a, 3);
    return borrowed * 10 + (move a).take();
};
)") == 91);
    CHECK(helpers::raised(std::string{source} + R"(
pub const main = fn(): i32 { let a = A{ .a = 1 }; return (move a).take() + (move a).take(); };
)",
                          sema::error::READ_OF_UNDEFINED));
}

TEST_CASE("A method that doesn't match points at the impl that could write its own") {
    // Even a default isn't taken silently, which would hide a mistyped override
    const auto body{GENERATE(std::string_view{";"}, std::string_view{" { return 0; };"})};
    check_noted(fmt::format(R"(const I = interface {{ pub const f = fn(&self, k: i32): i32{} }};
const A = struct {{ a: i32, pub const f = fn(&self): i32 {{ return 1; }}; }};
impl I for A {{}}
)",
                            body),
                sema::error::IMPL_SIGNATURE_MISMATCH,
                2);
}

TEST_CASE("A call that doesn't fit points at the other method of its name") {
    // Lines 5 and 6 of `BOTH` declare the type's own and the interface's
    SECTION("the type's own called with the interface's arguments") {
        const auto call{GENERATE(std::string_view{"a.f(3)"}, std::string_view{"A.f(&a, 3)"})};
        check_noted(fmt::format("{}pub const main = fn(): i32 {{ let a = A{{ .a = 1 }}; "
                                "return {}; }};",
                                BOTH,
                                call),
                    sema::error::ARITY_MISMATCH,
                    6);
    }

    SECTION("the interface's called with the type's own arguments") {
        check_noted(fmt::format("{}pub const main = fn(): i32 {{ let a = A{{ .a = 1 }}; "
                                "return I.f(&a); }};",
                                BOTH),
                    sema::error::ARITY_MISMATCH,
                    5);
    }

    SECTION("an argument of the other's type") {
        check_noted(R"(const I = interface { pub const f = fn(&self, k: bool): i32; };
const A = struct { a: i32, pub const f = fn(&self, k: i32): i32 { return k; }; };
impl I for A { pub const f = fn(&self, k: bool): i32 { return 1; }; }
pub const main = fn(): i32 { let a = A{ .a = 1 }; return a.f(true); };
)",
                    sema::error::TYPE_MISMATCH,
                    2);
    }
}

} // namespace ghoti::tests
