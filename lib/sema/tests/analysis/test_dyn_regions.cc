#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "sema/warnings.hh"

namespace ghoti::tests {

namespace {

using sema::error;

[[nodiscard]] auto analyzed(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.regions_policy = sema::warning_level::WARN}, {});
}

[[nodiscard]] auto warned(std::string_view source) -> std::vector<error> {
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    std::vector<error> codes;
    for (const auto& warning : found.warnings) { codes.emplace_back(warning.get_error()); }
    return codes;
}

constexpr std::string_view HANDLER{R"(
pub const Handler = struct<'r> { run: dyn (Fn(): i32 + 'r) };
pub const Plain = struct { run: dyn (Fn(): i32 + 'static) };
const one = fn(): i32 { return 1; };
const keep = fn<'a>(h: &mut Handler<'a>, n: &'a i32): void {
    h.run = fn(): i32 |n| { return *n; };
};
)"};

constexpr std::string_view SHAPE{R"(
pub const Shape = interface { pub const area = fn(&self): i32; };
pub const Side = struct<'r> { at: &'r i32 };
impl<'r> Shape for Side<'r> { pub const area = fn(&self): i32 { return *self.at; }; }
pub const Unit = struct { n: i32 };
impl Shape for Unit { pub const area = fn(&self): i32 { return self.n; }; }
pub const Holds = struct<'r> { s: &'r dyn Shape };
pub const Lasts = struct<'r> { s: &'r dyn (Shape + 'static) };
)"};

} // namespace

TEST_CASE("A field holding a `dyn Fn` names a region, and either fix settles it") {
    const auto [source,
                declared,
                fixed]{GENERATE(table<std::string_view, std::string_view, std::string_view>({
        {"pub const S = struct { f: dyn Fn(n: i32): i32 }; pub let s: S = undefined;",
         "pub const S = struct<'r> { f: dyn (Fn(n: i32): i32 + 'r) }; pub let s: S = undefined;",
         "pub const S = struct { f: dyn (Fn(n: i32): i32 + 'static) }; pub let s: S = undefined;"},
        {"pub const S = struct<'a> { n: &'a i32, f: dyn Fn(): i32 }; pub let s: S = undefined;",
         "pub const S = struct<'a> { n: &'a i32, f: dyn (Fn(): i32 + 'a) }; "
         "pub let s: S = undefined;",
         "pub const S = struct<'a> { n: &'a i32, f: dyn (Fn(): i32 + 'static) }; "
         "pub let s: S = undefined;"},
        {"pub const S = struct { f: &dyn Fn(): i32 }; pub let s: S = undefined;",
         "pub const S = struct<'r> { f: &dyn (Fn(): i32 + 'r) }; pub let s: S = undefined;",
         "pub const S = struct { f: &dyn (Fn(): i32 + 'static) }; pub let s: S = undefined;"},
        {"pub const S = struct { f: dyn\tFn(g: dyn Fn(): i32): i32 }; pub let s: S = undefined;",
         "pub const S = struct<'r> { f: dyn\t(Fn(g: dyn Fn(): i32): i32 + 'r) }; "
         "pub let s: S = undefined;",
         "pub const S = struct { f: dyn\t(Fn(g: dyn Fn(): i32): i32 + 'static) }; "
         "pub let s: S = undefined;"},
    }))};
    CAPTURE(source);
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& warning{*found.warnings.begin()};
    CHECK(warning.get_error() == error::MISSING_REGION);
    REQUIRE(warning.get_fixes().size() == 2);
    CHECK(helpers::edited(source, warning.get_fixes()[0].edits) == declared);
    CHECK(helpers::edited(source, warning.get_fixes()[1].edits) == fixed);
    CHECK(warned(declared).empty());
    CHECK(warned(fixed).empty());
}

TEST_CASE("The `&` of a `&dyn Fn` may name what the function captured") {
    CHECK(warned("pub const S = struct<'r> { f: &'r dyn Fn(): i32 }; pub let s: S = undefined;")
              .empty());
}

TEST_CASE("A field holding the address of a function borrows nothing") {
    CHECK(warned("pub const S = struct { f: fn(): i32 }; pub let s: S = undefined;").empty());
}

TEST_CASE("What a stored closure captured lives as long as the field's region") {
    const auto with{
        [](std::string_view source) { return warned(std::string{HANDLER} + std::string{source}); }};
    CHECK(with("pub const f = fn<'a>(h: &mut Handler<'a>, n: &'a i32): void { keep(h, n); };")
              .empty());
    CHECK(with("pub const f = fn(h: &mut Handler, n: &i32): void { "
               "h.run = fn(): i32 |n| { return *n; }; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("pub const f = fn(h: &mut Handler): void { let n: i32 = 1; keep(h, &n); };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pub const f = fn(): i32 { let mut h: Handler = .{ .run = one }; "
               "{ let n: i32 = 1; keep(&mut h, &n); } return h.run(); };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pub const f = fn(): Plain { return .{ .run = one }; };").empty());
    CHECK(with("pub const f = fn(n: &i32): Plain { "
               "return .{ .run = fn(): i32 |n| { return *n; } }; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A trait object holds nothing that ends before its reference, unless it says more") {
    const auto with{
        [](std::string_view source) { return warned(std::string{SHAPE} + std::string{source}); }};
    const std::string_view accepted{
        GENERATE("pub const f = fn(p: &Side): &dyn Shape { return p; };",
                 "pub const f = fn<'a, 's>(p: &'a Side<'s>): &'a dyn Shape { return p; };",
                 "pub const f = fn<'a, 's>(p: &'a Side<'s>): &'a dyn (Shape + 's) { return p; };",
                 "pub const f = fn(p: &Unit): &dyn (Shape + 'static) { return p; };",
                 "pub const f = fn<'a>(p: &'a dyn (Shape + 'static)): &'a dyn (Shape + 'static) "
                 "{ return p; };",
                 "pub const f = fn(p: &Side): Holds { return .{ .s = p }; };",
                 "pub const f = fn(p: &Unit): Lasts { return .{ .s = p }; };",
                 "pub const f = fn(): i32 { let n: i32 = 1; let s: Side = .{ .at = &n }; "
                 "let d: &dyn Shape = &s; return d.area(); };")};
    CAPTURE(accepted);
    CHECK(with(accepted).empty());

    const std::string_view refused{
        GENERATE("pub const f = fn<'a>(p: &'a Side): &'a dyn (Shape + 'static) { return p; };",
                 "pub const f = fn<'a>(p: &'a dyn Shape): &'a dyn (Shape + 'static) { return p; };",
                 "pub const f = fn(p: &Side): Lasts { return .{ .s = p }; };")};
    CAPTURE(refused);
    CHECK(with(refused) == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A call that says nothing of its result leaves what the object holds unknown") {
    const std::string_view callee{
        GENERATE("fn(s: &Side): &dyn Shape", "dyn Fn(s: &Side): &dyn Shape")};
    CAPTURE(callee);
    const auto with{[&](std::string_view result) {
        return warned(std::string{SHAPE} + "pub const f = fn<'a>(g: " + std::string{callee} +
                      ", s: &'a Side<'a>): &'a dyn " + std::string{result} + " { return g(s); };");
    }};
    CHECK(std::ranges::contains(with("(Shape + 'static)"), error::UNDECLARED_OUTLIVES));
    if (callee.starts_with("fn")) { CHECK(with("Shape").empty()); }
}

TEST_CASE("What a trait object gives may outlive the reference to it when its region says so") {
    const auto source{[](std::string_view object) {
        return "pub const Get = interface { Item: type; pub const get = fn(&self): Item; }; "
               "pub const f = fn<'a, 's>(d: &'a dyn " +
               std::string{object} + "): &'s i32 { return d.get(); };";
    }};
    CHECK(warned(source("(Get(Item = &'s i32) + 's)")).empty());
    CHECK(warned(source("(Get(Item = &'s i32) + 'a)")) == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A `&dyn I` field needs one region, and one held by value its own") {
    constexpr std::string_view start{"pub const I = interface { pub const f = fn(&self): i32; }; "};
    const std::string held{std::string{start} +
                           "pub const S = struct { p: &dyn I }; pub let s: S = undefined;"};
    const auto        found{analyzed(held)};
    REQUIRE(found.warnings.size() == 1);
    CHECK(helpers::edited(held, found.warnings.begin()->get_fixes()[0].edits) ==
          std::string{start} +
              "pub const S = struct<'r> { p: &'r dyn I }; pub let s: S = undefined;");

    const std::string argument{
        std::string{start} + "const At = fn(comptime T: type): type { return struct { p: ^T }; }; "
                             "pub const S = struct { p: At(dyn I) }; pub let s: S = undefined;"};
    const auto inner{analyzed(argument)};
    helpers::check_errors<sema::diagnostic>(inner.errors);
    REQUIRE(inner.warnings.size() == 1);
    const auto& fixes{inner.warnings.begin()->get_fixes()};
    REQUIRE(fixes.size() == 2);
    for (const auto& fix : fixes) { CHECK(warned(helpers::edited(argument, fix.edits)).empty()); }
}

} // namespace ghoti::tests
