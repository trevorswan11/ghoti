#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/astgen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("A region has to be declared, once, and not by a built-in name") {
    const auto [source, code, column]{GENERATE(table<std::string_view, error, usize>({
        {"const f = fn(x: &'r i32): void { _ = x; };", error::UNKNOWN_REGION, 17},
        {"const f = fn(x: []'b u8): void { _ = x; };", error::UNKNOWN_REGION, 18},
        {"const f = fn(x: dyn (Fn(): i32 + 'b)): void { _ = x; };", error::UNKNOWN_REGION, 33},
        {"const f = fn<'a: 'b>(x: &'a i32): void { _ = x; };", error::UNKNOWN_REGION, 17},
        {"const S = struct { p: &'r i32 };", error::UNKNOWN_REGION, 23},
        {"const f = fn<'a, 'a>(x: &'a i32): void { _ = x; };", error::DUPLICATE_REGION, 17},
        {"const f = fn<'static>(x: &'static i32): void { _ = x; };", error::RESERVED_REGION, 13},
        {"const f = fn<'self>(x: i32): void { _ = x; };", error::RESERVED_REGION, 13},
        {"const f = fn(x: &'self i32): void { _ = x; };", error::RESERVED_REGION, 17},
        {"const S = struct<'r> { p: &'r i32, const f = fn<'r>(x: &'r i32): void { _ = x; }; };",
         error::DUPLICATE_REGION,
         48},
        {"const f = fn<'a, 'b>(x: &'a i32): void where 'b: 'a { _ = x; };",
         error::MISPLACED_REGION_BOUND,
         45},
        {"const f = fn(x: i32): void where @TypeOf(x): 'a { _ = x; };", error::UNKNOWN_REGION, 45},
    }))};
    CAPTURE(source);
    helpers::expect_diagnostics(source, sema::diagnostic{code, std::pair{0UZ, column}});
}

TEST_CASE("Moving a misplaced bound into its list leaves the rest as it was") {
    const auto [source, says]{GENERATE(table<std::string_view, std::string_view>({
        {"const f = fn<'a, 'b>(x: &'a i32, y: &'b i32): void where 'b: 'a { _ = x; _ = y; };",
         "const f = fn<'a, 'b: 'a>(x: &'a i32, y: &'b i32): void { _ = x; _ = y; };"},
        {"const f = fn<'a, 'b: 'a, 'c>(x: &'c i32, y: &'b i32): void where 'b: 'c { _ = x; _ = y; "
         "};",
         "const f = fn<'a, 'b: 'a + 'c, 'c>(x: &'c i32, y: &'b i32): void { _ = x; _ = y; };"},
    }))};
    CAPTURE(source);
    const auto found{helpers::analysis_diagnostics(source)};
    REQUIRE(found.errors.size() == 1);
    REQUIRE(found.errors[0].get_fixes().size() == 1);
    CHECK(helpers::edited(source, found.errors[0].get_fixes()[0].edits) == says);
}

TEST_CASE("A region reaches everything inside what declares it") {
    helpers::expect_accepted(R"(
        const Option = fn(comptime T: type): type { return union(enum) { some: T, none: void }; };
        const Words = struct<'r> {
            rest: []'r u8,
            held: []'self mut u8,

            pub const all = fn<'a>(&'a self): []'r u8 { return self.rest; };
            pub const next = fn<'a>(&'a mut self): Option(&'a u8) { _ = self; return .none; };
            pub const bound = fn(self): void where 'r: 'static { _ = self; };
        };
        impl builtin.Drop for Words { pub const drop = fn(&mut self): void { _ = self; }; }
        const Tokens = fn<'r>(comptime T: type): type { return struct { rest: []'r T }; };
        const Show = interface { pub const show = fn<'a>(&'a self): &'a i32; };
        impl<'r>(T: type) Show for Tokens<'r>(T) {
            pub const show = fn<'a>(&'a self): &'a i32 { _ = self; return &1; };
        }
        const pick = fn<'a, 'b: 'a>(x: &'a i32, y: &'b i32): &'a i32 { _ = y; return x; };
        const all = fn<'a>(w: Words<'a>, t: &'a Tokens<'a>(u8)): Option([]'a u8) {
            _ = t.show();
            return .{ .some = w.rest };
        };
        const each = fn(f: impl Fn<'a>(x: &'a i32): &'a i32): i32 { return *f(&3); };
        const none = fn<'a: 'self>(x: &'a i32): void { _ = x; };
        pub const run = fn(): i32 {
            let a = 1;
            let b = 2;
            let mut bytes: [1]u8 = .{ 0 };
            let w: Words<'static> = .{ .rest = "abc", .held = &mut bytes };
            let t: Tokens(u8) = .{ .rest = "x" };
            _ = all(move w, &t);
            none(&a);
            return *pick(&a, &b) + each(fn<'a>(x: &'a i32): &'a i32 { return x; });
        };
)");
}

TEST_CASE("Regions are erased, so they make no second type or instance") {
    helpers::expect_accepted(R"(
        const Words = struct<'r> { rest: []'r u8 };
        const f = fn<'a, 'b>(x: Words<'a>, y: Words<'b>): bool {
            comptime {
                if (@TypeOf(x) != @TypeOf(y) or Words<'a> != Words) { @compileError("two types"); }
                if (&'a u8 != &u8 or []'a u8 != []'static u8) { @compileError("two types"); }
            }
            return x.rest.len == y.rest.len;
        };
        pub const run = fn(): bool { return f(.{ .rest = "a" }, .{ .rest = "b" }); };
)");
}

TEST_CASE("UIR carries the regions a signature declares and its types name") {
    const auto dump{helpers::dump_uir(
        "const f = fn<'a, 'b: 'a>(x: &'a i32, y: []'b u8): &'static u8 { _ = x; return &y[0]; };")};
    CAPTURE(dump);
    CHECK(dump.contains("declares=<'a, 'b: 'a>"));
    CHECK(dump.contains("regions=<'a>"));
    CHECK(dump.contains("regions=<'b>"));
    CHECK(dump.contains("regions=<'static>"));
}

TEST_CASE("A bound on a region its own signature declares moves into the list") {
    const auto found{helpers::analysis_diagnostics(
        "const f = fn<'a, 'b>(x: &'a i32): void where 'b: 'a { _ = x; };")};
    REQUIRE(found.errors.size() == 1);
    const auto fixes{found.errors[0].get_fixes()};
    REQUIRE(fixes.size() == 1);
    REQUIRE(fixes[0].edits.size() == 2);
    CHECK(fixes[0].edits[0].replacement == ": 'a");
    CHECK(fixes[0].edits[0].span.start.column == 19);
    CHECK(fixes[0].edits[1].span == source_span{{0, 38}, {0, 51}});
}

} // namespace ghoti::tests
