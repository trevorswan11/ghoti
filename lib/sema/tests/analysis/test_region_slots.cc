#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "ast/id.hh"
#include "ast/statement.hh"
#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(
const Option = fn(comptime T: type): type { return union(enum) { some: T, none: void }; };
const Words = struct<'r> {
    rest: []'r u8,

    pub const next = fn(&mut self): []'r u8 { return self.rest; };
    pub const peek = fn(&self): []u8 { return self.rest; };
    pub const own = fn(self): []u8 { return self.rest; };
};
const Plain = struct<'r> {
    p: &'r i32,

    pub const get = fn(&self): &i32 { return self.p; };
};
const List = fn(comptime T: type): type {
    return struct {
        at: ^mut T,

        const Self = @This();
        pub const pop = fn(&mut self): T { return *self.at; };
        pub const last = fn(&self): &T { return @refFromPtr(self.at); };
        pub const both = fn(self, other: Self): T { _ = other; return *self.at; };
    };
};
const Tokens = fn<'r>(comptime T: type): type {
    return struct { rest: []'r T, pub const all = fn(&self): []'r T { return self.rest; }; };
};
impl<'q> Words<'q> { pub const tail = fn<'s>(&'s self, other: []'s u8): []'q u8 {
    _ = other;
    return self.rest;
}; }
impl Words { pub const first = fn(&self): &u8 { return &self.rest[0]; }; }
const Text = []'static u8;
)"};

// What hover says the result of the function `name` borrows from, `nothing` when it says nothing
[[nodiscard]] auto borrows(std::string_view source, std::string_view name) -> std::string {
    mod::memory_loader loader;
    loader.add("main.gh", fmt::format("{}{}", PRELUDE, source));
    const auto run{helpers::analyze_files(loader, "main.gh", {.index = true})};
    REQUIRE(run->out->succeeded());
    const auto& m{*run->modules->find_file_module("main.gh")};
    std::string shown{"undeclared"};
    for (const auto id : m.ast.nodes_of<ast::decl_stmt>()) {
        const auto& decl{m.ast.get_as<ast::decl_stmt>(id)};
        if (m.source_of(ast::node_id{decl.name}) != name) { continue; }
        shown = std::string{m.index.borrows_of(ast::node_id{decl.name}).value_or("nothing")};
    }
    return shown;
}

} // namespace

TEST_CASE("A result borrows from what its signature says, or what the default rule does") {
    const auto [signature, expected]{GENERATE(table<std::string_view, std::string_view>({
        {"(x: &i32): &i32 { return x; }", "`x`"},
        {"(x: &i32, y: &i32): &i32 { _ = y; return x; }", "`x` or `y`"},
        {"(x: &i32, n: i32): &i32 { _ = n; return x; }", "`x`"},
        {"(x: &i32): i32 { return *x; }", "nothing"},
        {"<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; return x; }", "`x`"},
        {"<'a, 'b: 'a>(x: &'a i32, y: &'b i32): &'a i32 { _ = y; return x; }", "`x` or `y`"},
        {"<'a, 'b: 'a>(x: &'a i32, y: &'b i32): &'b i32 { _ = x; return y; }", "`y`"},
        {"<'a, 'b: 'a, 'c: 'b>(x: &'a i32, y: &'b i32, z: &'c i32): &'a i32 { _ = y; _ = z; "
         "return x; }",
         "`x` or `y` or `z`"},
        {"(x: []u8): []'static u8 { _ = x; return \"a\"; }", "`'static`"},
        {"(x: []u8): Text { _ = x; return \"a\"; }", "`'static`"},
        {"(x: []u8, y: &mut i32): Option([]u8) { _ = y; return .{ .some = x }; }", "`x` or `y`"},
        // Nothing written through a result is reached through what can only be read
        {"(x: []u8, y: []mut u8): []mut u8 { _ = x; return y; }", "`y`"},
        {"(x: []u8): []mut u8 { _ = x; return undefined; }", "nothing"},
        // A type's own regions, named or not
        {"(w: Words): []u8 { return w.rest; }", "`w`"},
        {"<'a>(w: &Words<'a>): []'a u8 { return w.rest; }", "`w`"},
        {"<'a>(t: []'a u8, u: []u8): Words<'a> { _ = u; return .{ .rest = t }; }", "`t`"},
        {"(t: []u8): Words { return .{ .rest = t }; }", "`t`"},
        {"(p: Plain): &i32 { return p.p; }", "`p`"},
        {"<'a>(t: Tokens<'a>(u8), u: []u8): []'a u8 { _ = u; return t.rest; }", "`t`"},
    }))};
    CAPTURE(signature);
    CHECK(borrows(fmt::format("pub const f = fn{};\n", signature), "f") == expected);
}

TEST_CASE("A method's result borrows from its receiver, unless it names a region or holds a `T`") {
    constexpr std::string_view USE{R"(
pub const run = fn(w: &mut Words, l: &mut List([]u8), t: &Tokens(u8), p: &Plain): usize {
    return w.next().len + w.peek().len + w.own().len + l.pop().len + l.last().len +
        l.both(l).len + t.all().len + w.tail("a").len + w.first() + @as(usize, @intFromBool(p.get() == 1));
};
)"};
    CHECK(borrows(USE, "next") == "`self`");
    CHECK(borrows(USE, "peek") == "`self`");
    CHECK(borrows(USE, "own") == "`self`");
    CHECK(borrows(USE, "get") == "`self`");
    CHECK(borrows(USE, "last") == "`self`");
    CHECK(borrows(USE, "all") == "`self`");
    // An impl's own names for its target's regions, or none
    CHECK(borrows(USE, "tail") == "`self`");
    CHECK(borrows(USE, "first") == "`self`");
    CHECK(borrows(USE, "pop") == "nothing");
    CHECK(borrows(USE, "both") == "nothing");
}

TEST_CASE("A type takes as many regions as it declares, or none") {
    const auto [source, column]{GENERATE(table<std::string_view, usize>({
        {"const W = struct<'r> { p: &'r i32 }; const f = fn<'a, 'b>(w: W<'a, 'b>): void { _ = w; "
         "};",
         61},
        {"const W = struct { p: i32 }; const f = fn<'a>(w: W<'a>): void { _ = w; };", 49},
        {"const f = fn<'a>(w: i32<'a>): void { _ = w; };", 20},
    }))};
    CAPTURE(source);
    helpers::expect_diagnostics(source,
                                sema::diagnostic{error::REGION_ARITY, std::pair{0UZ, column}});
}

TEST_CASE("A region nothing borrows from is refused, unless a raw pointer may stand for it") {
    const auto [source, column]{GENERATE(table<std::string_view, usize>({
        {"const f = fn<'a>(x: i32): void { _ = x; };", 13},
        {"const f = fn<'a, 'b>(x: &'b i32): void { _ = x; };", 13},
        {"const S = struct<'r> { n: i32 };", 17},
        {"const U = union<'r>(enum) { n: i32 };", 16},
        {"const S = struct { n: i32 }; impl<'r> S { pub const f = fn(&self): void {}; }", 34},
    }))};
    CAPTURE(source);
    helpers::expect_diagnostics(source,
                                sema::diagnostic{error::UNUSED_REGION, std::pair{0UZ, column}});

    helpers::expect_accepted(
        "const Guard = struct<'m> { at: ^i32 };\n"
        "const Held = fn<'m>(comptime T: type): type { return struct { at: ^T "
        "}; };\npub const f = fn(g: Guard, h: Held(u8)): void { _ = g; _ = h; };");
}

TEST_CASE("An `impl` bound before a parameter is no parameter itself") {
    constexpr std::string_view source{R"(
const pick = fn(cond: impl Fn(): bool, x: &i32): &i32 { _ = cond(); return x; };
const Cell = struct {
    n: i32,
    pub const at = fn(&self, cond: impl Fn(): bool, x: &i32): &i32 { _ = cond(); _ = x; return &self.n; };
};
const yes = fn(): bool { return true; };
pub const run = fn(c: &Cell, x: &i32): i32 { return pick(yes, x) + c.at(yes, x); };
)"};
    CHECK(borrows(source, "pick") == "`x`");
    CHECK(borrows(source, "at") == "`self`");
}

TEST_CASE("A region written among a constructor's other arguments is kept") {
    constexpr std::string_view source{R"(
const Row = fn(comptime n: usize, comptime T: type, comptime m: usize): type {
    return struct { v: T, pub const size = n + m; };
};
const first = fn<'a>(r: Row(1, &'a i32, 2), y: &i32): &'a i32 { _ = y; return r.v; };
const second = fn<'a>(y: &i32, r: Row(1, &'a i32, 2)): Row(3, &'a i32, 4) { _ = y; return .{ .v = r.v }; };
pub const run = fn(r: Row(1, &i32, 2), y: &i32): i32 { return first(r, y) + *second(y, r).v; };
)"};
    CHECK(borrows(source, "first") == "`r`");
    CHECK(borrows(source, "second") == "`r`");
}

TEST_CASE("A result may borrow from any value of a pack") {
    constexpr std::string_view source{R"(
const only = fn(xs: auto...): &i32 { return xs[0]; };
const last = fn(n: i32, xs: auto...): &i32 { _ = n; return xs[1]; };
const beside = fn<'a>(x: &'a i32, xs: auto...): &'a i32 { _ = xs; return x; };
pub const run = fn(x: &i32, y: &i32): i32 { return only(x) + last(1, 2, y) + beside(x, y); };
)"};
    CHECK(borrows(source, "only") == "`xs`");
    CHECK(borrows(source, "last") == "`xs`");
    CHECK(borrows(source, "beside") == "`x`");
}

TEST_CASE("`@TypeOf` of a parameter says what that parameter's type does") {
    constexpr std::string_view source{R"(
const f = fn<'a>(x: &'a i32, a: i32, y: @TypeOf(x), b: i32, z: @TypeOf(y), w: &i32): &'a i32 {
    _ = a; _ = y; _ = b; _ = z; _ = w;
    return x;
};
pub const run = fn(x: &i32): i32 { return *f(x, 1, x, 2, x, x); };
)"};
    CHECK(borrows(source, "f") == "`x` or `y` or `z`");
}

TEST_CASE("A type that only borrows `mut` leaves out what can only be read") {
    constexpr std::string_view source{R"(
const Buffer = struct<'r> { items: []'r mut u8 };
const View = struct<'r> { items: []'r u8 };
const copy = fn(from: []u8, to: []mut u8): Buffer { _ = from; return .{ .items = to }; };
const view = fn(from: []u8, to: []mut u8): View { _ = to; return .{ .items = from }; };
pub const run = fn(a: []u8, b: []mut u8): usize {
    return copy(a, b).items.len + view(a, b).items.len;
};
)"};
    CHECK(borrows(source, "copy") == "`to`");
    CHECK(borrows(source, "view") == "`from` or `to`");
}

} // namespace ghoti::tests
