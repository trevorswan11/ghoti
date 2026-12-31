#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "helpers/ast.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"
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

TEST_CASE("a method whose clause its type doesn't meet is reported only where it's used") {
    constexpr std::string_view SHAPES{R"(
const Named = interface { K: type; pub const k = fn(&self): i32; };
const Extra = interface : Named {
    pub const one = fn(&self): i32 { return self.k() + 1; };
    pub const twice = fn(&self): i32 where @This().K: builtin.Copy { return self.k() * 2; };
};
impl(I: type) Extra for I where I: Named {}
const Held = fn(comptime T: type): type { return struct { v: T,
    pub const get = fn(&self): &T { return &self.v; };
    pub const dup = fn(&self): T where T: builtin.Copy { return self.v; };
}; };
const Owner = struct { x: i32 };
impl builtin.Drop for Owner { pub const drop = fn(&mut self): void { _ = self; }; }
const A = struct {}; impl Named for A { const K = i32; pub const k = fn(&self): i32 { return 4; }; }
const B = struct {}; impl Named for B { const K = Owner; pub const k = fn(&self): i32 { return 5; }; }
const both = fn(comptime T: type, t: &T): i32 where T: Named { return t.one(); };
)"};
    CHECK(helpers::compile_and_run(std::string{SHAPES} + R"(
pub const main = fn(): i32 {
    let a: A = .{};
    let b: B = .{};
    let held: Held(Owner) = .{ .v = .{ .x = 1 } };
    return a.twice() * 1 + b.one() * 2 + both(B, &b) * 2 + held.get().x;
};
)") == 33);

    // Every use is reported, where it is
    const auto found{
        helpers::analysis_diagnostics(std::string{SHAPES} + R"(pub const main = fn(): i32 {
    let b: B = .{};
    let held: Held(Owner) = .{ .v = .{ .x = 1 } };
    _ = held.dup();
    return b.twice() + b.twice();
};
)")};
    REQUIRE(found.errors.size() == 3);
    constexpr std::array<std::pair<usize, std::string_view>, 3> WANTED{{
        {20, "'dup' requires 'Owner: Copy'"},
        {21, "'twice' requires 'Owner: Copy'"},
        {21, "'twice' requires 'Owner: Copy'"},
    }};
    for (usize i{0}; i < WANTED.size(); ++i) {
        const auto& d{found.errors[i]};
        CHECK(d.get_error() == sema::error::UNMET_BOUND);
        CHECK(d.get_message() == WANTED[i].second);
        REQUIRE(d.get_span());
        CHECK(d.get_span()->start.line + 1 == WANTED[i].first);
        CHECK(d.get_notes().size() == 1);
    }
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

TEST_CASE("A function whose clause doesn't hold is no more a value or an export than a call") {
    const auto [declared, body]{GENERATE(table<std::string_view, std::string_view>({
        {"const Held = fn(comptime T: type): type { return struct { v: T, "
         "pub const dup = fn(&self): T where T: builtin.Copy { return self.v; }; }; };",
         "let f: fn(h: &Held(Owner)): Owner = Held(Owner).dup; _ = f;"},
        {"", "let n = 1i32; let f = fn(): void where (false) |n| { _ = n; }; f();"},
        {"",
         "let n = 1i32; let f = fn(): void where (false) |n| { _ = n; }; "
         "let g: dyn Fn(): void = f; g();"},
        {"const M = fn(comptime T: type): type { return struct { "
         "pub const go = fn() callconv(.c): void where (@sizeOf(T) == 1) {}; }; }; "
         "comptime { @export(M(i32).go, .{ .name = \"go\" }); }",
         ""},
    }))};
    CAPTURE(declared, body);
    CHECK(helpers::raised(
        fmt::format("const Owner = struct {{ n: i32 }}; impl builtin.Drop for Owner {{ "
                    "pub const drop = fn(&mut self): void {{ _ = self; }}; }}\n{}\n"
                    "pub const main = fn(): i32 {{ {} return 0; }};\n",
                    declared,
                    body),
        sema::error::UNMET_BOUND));
}

TEST_CASE("What a clause's `@compileError` says is kept as it was written, empty or not") {
    const auto found{helpers::analysis_diagnostics(
        "const f = fn(comptime T: type, x: T): T where (if (@sizeOf(T) <= 4) true else "
        "@compileError(\"T: too big\")) { return x; };\n"
        "pub const main = fn(): i32 { return @intCast(f(u64, 1)); };\n")};
    REQUIRE(found.errors.size() == 1);
    CHECK(UNWRAP(found.errors[0].get_message()) == "T: too big");
    CHECK(
        helpers::raised("const I = interface { pub const m = fn(&self): i32; }; "
                        "impl(T: type) I for T where (@compileError(\"\")) { "
                        "pub const m = fn(&self): i32 { return 1; }; }\n"
                        "pub const main = fn(): i32 { return if (@implements(i32, I)) 1 else 2; };",
                        sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("A default no call may leave off without what it needs says which call did") {
    const auto found{helpers::analysis_diagnostics(R"(
const less = fn(comptime T: type): fn(a: &T, b: &T): bool where T: builtin.PartialComparable {
    return fn(a: &T, b: &T): bool { return *a < *b; };
};
const order = fn(comptime T: type, x: T, by: impl Fn(a: &T, b: &T): bool = less(T)): bool {
    return by(&x, &x);
};
const P = struct { x: i32 };
pub const main = fn(): i32 { let p: P = .{ .x = 1 }; return @intFromBool(order(P, p)); };
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(std::ranges::any_of(found.errors[0].get_notes(), [](const auto& note) {
        return note.text == "`by` is left to its default here";
    }));
}

TEST_CASE("A clause reads types and what is known, never a runtime parameter's value") {
    const auto clause{GENERATE("x: J", "(x.k == 7)")};
    CAPTURE(clause);
    CHECK(helpers::raised(
        fmt::format("const J = interface {{ pub const go = fn(&self): i32; }};\n"
                    "const S = struct {{ k: i32 }};\n"
                    "impl J for S {{ pub const go = fn(&self): i32 {{ return self.k; }}; }}\n"
                    "const f = fn(x: &auto): i32 where {} {{ return x.go(); }};\n"
                    "pub const main = fn(): i32 {{ let s: S = .{{ .k = 7 }}; return f(&s); }};\n",
                    clause),
        sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("What a nested clause's `@compileError` says reaches the outer one whole") {
    const auto found{helpers::analysis_diagnostics(R"(
const check = fn(comptime T: type): bool { @compileError("bad"); };
const I = interface { pub const m = fn(&self): i32; };
impl(T: type) I for T where (check(T)) { pub const m = fn(&self): i32 { return 1; }; }
const f = fn(comptime T: type): i32 where (@implements(T, I)) { return 1; };
pub const main = fn(): i32 { return f(i32); };
)")};
    REQUIRE_FALSE(found.errors.empty());
    CHECK(
        std::ranges::none_of(found.errors, [](const auto& d) { return d.get_message()->empty(); }));
    CHECK(std::ranges::any_of(found.errors,
                              [](const auto& d) { return d.get_message()->contains("bad"); }));
}

} // namespace ghoti::tests
