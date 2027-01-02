#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "helpers/astgen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using helpers::mock_file;
using sema::error;

auto check_lowering(std::string_view input, std::vector<sema::diagnostic> expected) -> void {
    helpers::check_astgen_against(input, {}, expected);
}

auto check_lowers(std::string_view input) -> void { check_lowering(input, {}); }

[[nodiscard]] auto expected_diag(usize col) -> sema::diagnostic {
    return {sema::error::SHADOWING_DECLARATION, std::pair{0UZ, col}};
}

// The first error code analyzing `src` reports, if any
[[nodiscard]] auto first_collect_error(std::string_view src) -> stdx::option<sema::error> {
    const auto found{helpers::analysis_diagnostics(src)};
    if (found.errors.empty()) { return stdx::none; }
    return found.errors[0].get_error();
}

} // namespace

TEST_CASE("A local may not take a name a later module declaration takes") {
    check_lowering("const f = fn(): i32 { let later = 2; return later; };\nconst later = 5;",
                   {{error::SHADOWING_DECLARATION, std::pair{0UZ, 26UZ}}});
}

TEST_CASE("An inner local may reuse a name its enclosing block declares further on") {
    check_lowers("const f = fn(): i32 { { let x = 1; _ = x; } let x = 2; return x; };");
}

TEST_CASE("A loop capture may reuse a name its function declares further on") {
    check_lowers(
        "const f = fn(n: usize): usize { for (0..n) |i| { _ = i; } let mut i = n; return i; };");
}

TEST_CASE("An errdefer copied onto a later exit doesn't shadow what that exit declares") {
    check_lowers(R"(
        const f = fn(x: auto): @TypeOf(x) {
            errdefer |e| { _ = e; }
            if (x) |v| { _ = v; } else |e| { _ = e; return x; }
            return x;
        };
    )");
}

TEST_CASE("An errdefer capture still may not shadow an earlier name") {
    check_lowering(
        "const f = fn(x: auto): @TypeOf(x) { let e = 1; _ = e; errdefer |e| {} return x; };",
        {{error::SHADOWING_DECLARATION, std::pair{0UZ, 64UZ}}});
}

TEST_CASE("An inner local may not take a name its enclosing block already declares") {
    check_lowering("const f = fn(): i32 { let x = 2; { let x = 1; _ = x; } return x; };",
                   {{error::SHADOWING_DECLARATION, std::pair{0UZ, 39UZ}}});
}

TEST_CASE("A member declared after a local of the same name is still shadowed") {
    check_lowering(
        "const S = struct { pub const f = fn(): i32 { let k = 1; return k; }; pub const k = 3; };",
        {{error::SHADOWING_DECLARATION, std::pair{0UZ, 49UZ}}});
}

TEST_CASE("A shadowing local still binds, so its uses report nothing more") {
    check_lowering("const x = 1;\nconst f = fn(): i32 { let x = 2; return x + x; };",
                   {{error::SHADOWING_DECLARATION, std::pair{1UZ, 26UZ}}});
}

TEST_CASE("A method of a type declared in a method has a receiver of its own") {
    helpers::expect_accepted(R"(
const S = struct {
    x: i32,
    pub const f = fn(&self): i32 {
        const In = struct { y: i32, pub const g = fn(&self): i32 { return self.y; }; };
        let n: In = .{ .y = 3 };
        return n.g() + self.x;
    };
};
)");
    // A function that is no method of such a type still hides the method's
    CHECK(helpers::raised(R"(
const S = struct {
    pub const f = fn(&self): void { let g = fn(&self): i32 { return 1; }; _ = g; _ = self; };
};
)",
                          error::SHADOWING_DECLARATION));
}

TEST_CASE("The prelude's module name can't be shadowed") {
    check_lowering("const f = fn(): void { let builtin = 1; _ = builtin; };",
                   {{error::SHADOWING_DECLARATION, std::pair{0UZ, 27UZ}}});
}

TEST_CASE("Members may reuse an outer name but not their own type's") {
    check_lowers("const k = 1;\nconst S = struct { pub const k = 2; };");
    check_lowering("const S = struct { pub const S = 2; };",
                   {{error::SHADOWING_DECLARATION, std::pair{0UZ, 29UZ}}});
}

TEST_CASE("A bodyless signature's parameter names bind nothing a body reads") {
    const std::vector<mock_file> imports{{.path = "spec.gh", .source = "pub const v = 1;"}};
    helpers::check_astgen_against("import \"spec.gh\" as spec;\nconst I = interface { const f = "
                                  "fn(&self, spec: u8): void; };",
                                  imports,
                                  std::vector<sema::diagnostic>{});
}

TEST_CASE("A local used before its declaration is an error") {
    check_lowering("const f = fn(): i32 { let a = b; let b = 1; return a; };",
                   {{error::ILLEGAL_FIELD_ORDER_DEPENDENCY, std::pair{0UZ, 30UZ}}});
}

TEST_CASE("A local const function calling a later one is used before its declaration") {
    check_lowering("pub const main = fn(): i32 {\n"
                   "    const f = fn(): i32 { return g(); };\n"
                   "    const g = fn(): i32 { return 3; };\n"
                   "    return f();\n"
                   "};",
                   {{error::ILLEGAL_FIELD_ORDER_DEPENDENCY, std::pair{1UZ, 33UZ}}});
}

TEST_CASE("A local type naming a later one says how two can name each other") {
    const auto notes{[](std::string_view body) {
        const auto found{helpers::analysis_diagnostics(
            fmt::format("pub const main = fn(): void {{ {} }};", body))};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == error::ILLEGAL_FIELD_ORDER_DEPENDENCY);
        return found.errors[0].get_notes().size();
    }};
    CHECK(notes("const A = struct { b: ^B }; const B = struct { a: ^A }; _ = B; _ = A;") == 1);
    CHECK(notes("const A = struct { x: [n]u8 }; const n = 3; _ = n; _ = A;") == 0);
    CHECK(notes("let x: ^B = undefined; const B = struct {}; _ = x; _ = B;") == 0);
}

TEST_CASE("Module scope is order independent") {
    check_lowers("const a = b + 1;\nconst b = 2;\nconst f = fn(): i32 { return g(); };\n"
                 "const g = fn(): i32 { return a; };");
}

TEST_CASE("An undeclared name is reported where it is used") {
    check_lowering("const f = fn(): i32 { return missing; };",
                   {{error::UNDECLARED_IDENTIFIER, std::pair{0UZ, 29UZ}}});
}

TEST_CASE("A field named bare inside a method is reached through an instance") {
    check_lowering("const P = struct { x: i32, pub const get = fn(self): i32 { return x; }; };",
                   {{error::UNDECLARED_IDENTIFIER, std::pair{0UZ, 66UZ}}});
}

TEST_CASE("A missing import is a load error at its path") {
    check_lowering("import \"nowhere.gh\" as nowhere;",
                   {{error::MODULE_LOAD_ERROR, std::pair{0UZ, 7UZ}}});
}

TEST_CASE("An import inside a test is visible only there") {
    const std::vector<mock_file> imports{{.path = "lib.gh", .source = "pub const v = 1;"}};
    helpers::check_astgen_against(
        "test { import \"lib.gh\" as lib; _ = lib.v; }\nconst f = fn(): i32 { return lib.v; };",
        imports,
        std::vector<sema::diagnostic>{{error::UNDECLARED_IDENTIFIER, std::pair{1UZ, 29UZ}}});
}

TEST_CASE("A labeled jump needs a label that encloses it") {
    check_lowering("const f = fn(): void { loop { break :nowhere; } };",
                   {{error::ILLEGAL_CONTROL_FLOW, std::pair{0UZ, 37UZ}}});
    check_lowering("const f = fn(): void { blk: { continue :blk; } };",
                   {{error::ILLEGAL_CONTROL_FLOW, std::pair{0UZ, 40UZ}}});
}

TEST_CASE("A jump may not leave a defer body") {
    check_lowering("const f = fn(): void { loop { defer { break; } } };",
                   {{error::DEFER_BODY_JUMP, std::pair{0UZ, 38UZ}}});
    check_lowering("const f = fn(): i32 { defer { return 1; } return 0; };",
                   {{error::DEFER_BODY_JUMP, std::pair{0UZ, 30UZ}}});
    check_lowers("const f = fn(): void { defer { loop { break; } } };");
}

TEST_CASE("A `?` in a defer body is rejected without copying the defer into itself") {
    check_lowering("const f = fn(x: i32): void { defer { _ = x?; } };",
                   {{error::DEFER_BODY_JUMP, std::pair{0UZ, 41UZ}}});
}

TEST_CASE("If expression inner shadowing") {
    helpers::expect_diagnostics("const a = if (b) { let mut a: i32 = undefined; }; const b = true;",
                                expected_diag(27));
    helpers::expect_diagnostics(
        "const a = if (b) { let mut c: i32 = undefined; } else { let mut a: i32 = undefined; }; "
        "const b = true;",
        expected_diag(64));
}

TEST_CASE("Match shadowing assignee") {
    helpers::expect_diagnostics("const a = match (c) { b |a| => b, }; const b = 1; const c = 2;",
                                expected_diag(25));
    helpers::expect_diagnostics(
        "const a = match (c) { b => { let mut a: i32 = undefined; } }; const b = 1; const c = 2;",
        expected_diag(37));
    helpers::expect_diagnostics(
        "const a = match (b) { c => d, _ => { let mut a: i32 = undefined; } }; const b = 1; "
        "const c = 2; const d = 3;",
        expected_diag(45));
}

TEST_CASE("Match dispatch shadowing") {
    helpers::expect_diagnostics(
        "const a = match (e) { b |c| => { let mut c: i32 = undefined; } }; const b = 1; const e = "
        "2;",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 41UZ}});
}

TEST_CASE("Control-flow constructs are rejected as bare top-level statements") {
    CHECK(first_collect_error("if (true) { let a = 1; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("if comptime (true) { let a = 1; } else { let b = 2; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("match (1) { _ => 0 };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("while (true) { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("for (0..3) |_| { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("loop { };") == sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
    CHECK(first_collect_error("blk: { break :blk 1; };") ==
          sema::error::ILLEGAL_TOP_LEVEL_STATEMENT);
}

TEST_CASE("Binding control flow with a top-level `const` is still allowed") {
    CHECK_FALSE(first_collect_error("const a = if (true) 1 else 2;"));
    CHECK_FALSE(first_collect_error("const a = if comptime (true) 1 else 2;"));
    CHECK_FALSE(first_collect_error("const a = match (1) { 1 => 10, _ => 20 };"));
    CHECK_FALSE(first_collect_error("const a = blk: { break :blk 7; };"));
    CHECK_FALSE(
        first_collect_error("const go = fn(): void {}; @export(go, .{ .name = \"main\" });"));
}

TEST_CASE("Comptime function declaration") {
    helpers::expect_lowers("pub const work = fn(): i32 { return 1; };");
}

TEST_CASE("Defer statements respect identifier collection rules") {
    helpers::expect_diagnostics(
        "pub const main = fn(args: [][:0]u8): i32 { defer { let mut main: i32 = undefined; } };",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 59UZ}});
}

TEST_CASE("Function basic param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(f: bool): void {};",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 13UZ}});
}

TEST_CASE("Module-scope-only modifiers are rejected on a function-local declaration") {
    helpers::expect_diagnostics(
        "const f = fn(): void { pub let x = 5; };",
        sema::diagnostic{sema::error::ILLEGAL_LOCAL_DECL_MODIFIER, std::pair{0UZ, 23UZ}});

    helpers::expect_diagnostics(
        "const f = fn(): void { weak extern let g: i32; };",
        sema::diagnostic{sema::error::ILLEGAL_LOCAL_DECL_MODIFIER, std::pair{0UZ, 23UZ}});
}

TEST_CASE("Aggregate static members keep their visibility modifier inside a type constructor") {
    helpers::expect_lowers(R"(
        const Make = fn(): type {
            return struct {
                item: i32,
                pub const of = fn(v: i32): @This() { return .{ .item = v }; };
            };
        };
)");
}

TEST_CASE("Function self param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(f): void {};",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 13UZ}});
}

TEST_CASE("Function local param redeclaration") {
    helpers::expect_diagnostics(
        "const f = fn(a, a: bool): void {};",
        sema::diagnostic{sema::error::IDENTIFIER_REDECLARATION, std::pair{0UZ, 16UZ}});
}

TEST_CASE("Function block shadowing") {
    helpers::expect_diagnostics(
        "const f = fn(): void { let mut f = 3; };",
        sema::diagnostic{sema::error::SHADOWING_DECLARATION, std::pair{0UZ, 31UZ}});
}

TEST_CASE("Shadowing member/field declarations") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {sema::error::SHADOWING_DECLARATION, std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("const a = struct { let mut a = 2; };", expected_diag(27));
    helpers::expect_diagnostics("const a = struct { a: i32, let mut b = 2; };", expected_diag(19));
    helpers::expect_diagnostics("const a = enum {a};", expected_diag(16));
    helpers::expect_diagnostics("const a = enum {b const a = 2; };", expected_diag(24));
    helpers::expect_diagnostics("const a = union(enum) { a: i32 };", expected_diag(24));
    helpers::expect_diagnostics("const a = union(enum) { b: i32 const a = 2; };",
                                expected_diag(37));
}

TEST_CASE("A name matching a field or variant doesn't shadow it") {
    SECTION("Parameters named like struct fields") {
        CHECK_FALSE(first_collect_error(R"(
            const Point = struct {
                x: i32,
                y: i32,
                pub const init = fn(x: i32, y: i32): Point { return .{ .x = x, .y = y }; };
            };
            pub const main = fn(): i32 { return Point.init(1, 2).x; };
        )"));
    }

    SECTION("A local and a capture in a method") {
        CHECK_FALSE(first_collect_error(R"(
            const Point = struct {
                x: i32,
                y: i32,
                pub const sum = fn(&self, more: []i32): i32 {
                    let mut x = self.x + self.y;
                    for (more) |y| { x += y; }
                    return x;
                };
            };
            pub const main = fn(): i32 {
                const p = Point{ .x = 1, .y = 2 };
                return p.sum(&.{ 3, 4 });
            };
        )"));
    }

    SECTION("Union variants as a parameter and a match capture") {
        CHECK_FALSE(first_collect_error(R"(
            const Shape = union(enum) {
                circle: i32,
                square: i32,
                pub const scaled = fn(&self, circle: i32): i32 {
                    return match (self) {
                        .circle(|square|) => square * circle,
                        .square(|s|) => s,
                    };
                };
            };
            pub const main = fn(): i32 {
                const s: Shape = .{ .circle = 2 };
                return s.scaled(3);
            };
        )"));
    }

    SECTION("An enum variant as a parameter") {
        CHECK_FALSE(first_collect_error(R"(
            const Color = enum {
                red,
                blue,
                pub const pick = fn(red: bool): Color { return if (red) .red else .blue; };
            };
            pub const main = fn(): i32 { return if (Color.pick(true) == .red) 0 else 1; };
        )"));
    }

    SECTION("A bare name then means the parameter") {
        CHECK_FALSE(first_collect_error(R"(
            const P = struct {
                x: i32,
                pub const plus = fn(self, x: i32): i32 { return self.x + x; };
            };
            pub const main = fn(): i32 { return (P{ .x = 1 }).plus(2); };
        )"));
    }
}

TEST_CASE("A name matching a member declaration still shadows it") {
    CHECK(first_collect_error(R"(
        const P = struct {
            x: i32,
            const limit = 4;
            pub const clamp = fn(self, limit: i32): i32 { return if (self.x > limit) limit else self.x; };
        };
        pub const main = fn(): i32 { return (P{ .x = 9 }).clamp(3); };
    )") == error::SHADOWING_DECLARATION);
}

TEST_CASE("A parameter named like a field still shadows an outer name") {
    CHECK(first_collect_error(R"(
        const x = 1;
        const P = struct {
            x: i32,
            pub const plus = fn(self, x: i32): i32 { return self.x + x; };
        };
        pub const main = fn(): i32 { return (P{ .x = 1 }).plus(2); };
    )") == error::SHADOWING_DECLARATION);
}

TEST_CASE("A local may share a name with a method that takes `self`, and with no other member") {
    constexpr std::string_view source{R"(
const S = struct {{
    v: i32,
    const LIMIT: i32 = 3;
    const Inner = struct {{ a: i32 }};
    pub const make = fn(): i32 {{ return 1; }};
    pub const size = fn(&self): i32 {{ return self.v; }};
    pub const take = fn(self): i32 {{ return self.v; }};
    pub const grow = fn(&mut self): void {{ self.v += 1; }};
    pub const f = {};
}};
impl S {{ pub const g = {}; }}
)"};
    const auto                 body{[&](std::string_view form, std::string_view name) {
        const auto fn{fmt::format(fmt::runtime(form), name)};
        return fmt::format(source, fn, fn);
    }};
    const auto*                form{
        GENERATE("fn({0}: i32): i32 {{ return {0}; }}",
                 "fn(&self): i32 {{ let {0} = self.v; return {0}; }}",
                 "fn(x: builtin.Option(i32)): i32 {{ if (x) |{0}| return {0}; return 0; }}",
                 "fn(): i32 {{ let c = fn({0}: i32): i32 {{ return {0}; }}; return c(1); }}")};
    CAPTURE(form);
    const auto* hidden{GENERATE("size", "take", "grow")};
    helpers::expect_accepted(body(form, hidden));
    const auto* kept{GENERATE("LIMIT", "Inner", "make", "S")};
    CAPTURE(kept);
    CHECK(helpers::raised(body(form, kept), sema::error::SHADOWING_DECLARATION));
}

TEST_CASE("A hidden method is still reached through `self`") {
    helpers::expect_accepted(R"(
const S = struct {
    v: i32,
    pub const size = fn(&self): i32 { return self.v; };
    pub const more = fn(&self, size: i32): i32 { return self.size() + size; };
};
pub const main = fn(): i32 { let s: S = .{ .v = 1 }; return s.more(2); };
)");
}

} // namespace ghoti::tests
