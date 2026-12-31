#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The whole hover at `target` in `source`, null when there's no hover
[[nodiscard]] auto hover_json(std::string_view source, source_location target, bool markdown = true)
    -> lsp::json {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_hover.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto                      session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                module{UNWRAP(session->analyze(path))};
    const lsp::relation_index relations{session->get_manager()};
    const lsp::hover_context  context{
        .manager   = &session->get_manager(),
        .ctx       = &session->get_ctx(),
        .relations = [&] -> const lsp::relation_index& { return relations; },
        .markdown  = markdown,
    };
    return lsp::hover_at(context, *module, target).value_or(lsp::json{});
}

// The hover text at `target` in `source`, empty when there's no hover
[[nodiscard]] auto hover_text(std::string_view source, source_location target) -> std::string {
    const auto hover = hover_json(source, target);
    if (hover.is_null()) { return {}; }
    return read<std::string>(hover["contents"]["value"]);
}

// The fenced declaration a hover leads with
[[nodiscard]] auto hover_code(std::string_view source, source_location target) -> std::string {
    const auto                 text{hover_text(source, target)};
    constexpr std::string_view open{"```ghoti\n"};
    if (!text.starts_with(open)) { return {}; }
    const auto end{text.find("\n```", open.size())};
    return text.substr(open.size(), end - open.size());
}

} // namespace

TEST_CASE("hover names a builtin declaration by its std path where std is imported") {
    const auto with_std{hover_text("import std;\n"
                                   "pub const C = builtin.Comparable;\n",
                                   {1, 25})};
    INFO(with_std);
    CHECK(with_std.contains("pub const Comparable = interface"));
    CHECK(with_std.contains("`std.cmp.Comparable`, defined in `builtin` as `builtin.Comparable`"));

    const auto without{hover_text("pub const C = builtin.Comparable;\n", {0, 25})};
    INFO(without);
    CHECK(without.contains("pub const Comparable = interface"));
    CHECK_FALSE(without.contains("std.cmp.Comparable"));
}

TEST_CASE("hover on a builtin shows its signature and documentation") {
    const std::string_view source{"// @sizeOf in a comment\n"
                                  "const N = @sizeOf(u32);\n"
                                  "const W = @cfgValue(os == .windows);\n"
                                  "pub const main = fn(): i32 { return @intCast(N); };\n"};

    const auto size_of{hover_text(source, {1, 13})};
    INFO(size_of);
    CHECK(size_of.contains("@sizeOf(expression: auto): comptime_int"));
    CHECK(size_of.contains("size of the provided expression in bytes"));

    // On the `@` itself, and on a special form
    CHECK(hover_text(source, {3, 36}).contains("@intCast(comptime T: type, expression: auto): T"));
    CHECK(hover_text(source, {2, 12}).contains("@cfgValue(predicate): bool"));

    // A link to the docs site is cut to its text
    const auto type_of{hover_text("const T = @TypeOf(1, 2);\n", {0, 12})};
    INFO(type_of);
    CHECK(type_of.contains("their peer type:"));

    CHECK_FALSE(hover_text(source, {0, 5}).contains("comptime_int"));
}

TEST_CASE("hover on the compile-time heap builtins shows their signatures") {
    const std::string_view source{"const f = fn(): void {\n"
                                  "    if comptime { @comptimeFree(@comptimeAlloc(8, 8)); }\n"
                                  "};\n"};
    const auto             alloc{hover_text(source, {1, 35})};
    INFO(alloc);
    CHECK(alloc.contains("@comptimeAlloc(len: usize, alignment: usize): ^mut u8"));
    const auto free{hover_text(source, {1, 22})};
    INFO(free);
    CHECK(free.contains("@comptimeFree(ptr: ^mut u8): void"));
}

TEST_CASE("hover shows a generic function's where clause") {
    const auto text{hover_text("const pick = fn(comptime T: type, a: T, b: T): T where T: "
                               "builtin.Comparable {\n"
                               "    return if (a < b) b else a;\n"
                               "};\n"
                               "pub const main = fn(): i32 { return pick(i32, 1, 2); };\n",
                               {3, 37})};
    INFO(text);
    CHECK(text.contains("where T: builtin.Comparable"));
}

TEST_CASE("hover shows the interfaces a type derives") {
    const auto text{
        hover_text("@[derive(builtin.Equatable)]\n"
                   "const Point = struct { x: i32 };\n"
                   "pub const main = fn(): i32 { let p = Point{ .x = 1 }; return p.x; };\n",
                   {2, 38})};
    INFO(text);
    CHECK(text.contains("@[derive(builtin.Equatable)]"));
}

TEST_CASE("hover names a value copied out of a mutable array by its type") {
    const auto text{hover_code(R"(const V = struct { a: u32 };
pub const main = fn(): i32 {
    let mut vs = [_]V{ .{ .a = 1 } };
    let p = vs[0];
    return @intCast(p.a);
};
)",
                               {3, 8})};
    CHECK(text == "let p: V");
}

TEST_CASE("hover on a call says what each argument it left out is, and why (#1825)") {
    const std::string source{
        "const List = fn(comptime T: type): type { return struct { n: i32, pub const t = T; }; };\n"
        "const gather = fn(comptime C: type = List(u8), comptime N: i32 = 4, n: i32): C {\n"
        "    return .{ .n = n * N };\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let a = gather(1);\n"
        "    let b: List(u32) = gather(1);\n"
        "    return a.n + b.n;\n"
        "};\n"};
    const auto by_default{hover_text(source, {5, 14})};
    CHECK(by_default.contains("`C` is `List(u8)`, its default"));
    CHECK(by_default.contains("`N` is `4`, its default"));
    const auto used{hover_text(source, {6, 25})};
    CHECK(used.contains("`C` is `List(u32)`, from what the result is used as"));
    CHECK(used.contains("`N` is `4`, its default"));
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("hover names a type its own analysis declared after another root's analysis") {
    mod::overlay_loader loader;
    CHECK(loader.add("hover_skip.gh",
                     "import std;\n"
                     "@[derive(std.cmp.Comparable)]\n"
                     "pub const Entry = struct { key: u32, @[mark(std.cmp.Skip)] hits: u32 };\n"
                     "test \"entries compare\" { @expect(Entry{ .key = 1, .hits = 2 } == Entry{ "
                     ".key = 1, .hits = 3 }); }\n"));
    CHECK(loader.add("hover_option.gh",
                     "import std;\n"
                     "const waypoints = \"roygbv\";\n"
                     "const position_of = fn(inst: u8): std.Option(usize) {\n"
                     "    return blk: for (waypoints, 0..) |w, i| {\n"
                     "        if (w == inst) break :blk .of(i);\n"
                     "    } else .empty;\n"
                     "};\n"
                     "test position_of { @expect(position_of('o').unwrap_or(9) == 1); }\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze("hover_option.gh"))};
    DISCARD(UNWRAP(session->analyze("hover_skip.gh")));

    const auto hover{lsp::hover_at(
        {.manager = &session->get_manager(), .ctx = &session->get_ctx()}, *module, {7, 15})};
    REQUIRE(hover);
    const auto text{read<std::string>((*hover)["contents"]["value"])};
    INFO(text);
    CHECK(text.contains("fn(inst: u8): Option(usize)"));
}

TEST_CASE("hover types the names a loop or an `if` binds") {
    constexpr std::string_view source{
        "import std;\n"
        "pub const sum = fn(values: []i32, extra: std.Option(i32)): i32 {\n"
        "    let mut total: i32 = 0;\n"
        "    for (values) |each| { total += each; }\n"
        "    if (extra) |more| { total += more; }\n"
        "    return total;\n"
        "};\n"};
    CHECK(hover_code(source, {3, 18}) == "each: i32");
    CHECK(hover_code(source, {3, 35}) == "each: i32");
    CHECK(hover_code(source, {4, 16}) == "more: i32");
    CHECK(hover_text(source, {3, 18}).contains("Element of `values`, in a `for` loop in `sum`"));
    CHECK(hover_text(source, {4, 16}).contains("Payload of `extra`, in `if` in `sum`"));
}

TEST_CASE("hover on an untyped initializer shows the type it initializes") {
    constexpr std::string_view source{"const Pair = struct { a: i32, b: i32 };\n"
                                      "const make = fn(): Pair { return .{ .a = 1, .b = 2 }; };\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    const p: Pair = .{ .a = 3, .b = 4 };\n"
                                      "    return p.a + make().b;\n"
                                      "};\n"};
    CHECK(hover_code(source, {1, 33}) == "Pair");
    CHECK(hover_code(source, {3, 20}) == "Pair");
}

TEST_CASE("hover shows a tuple by its element types") {
    constexpr std::string_view source{
        "const Pair = struct { i32, bool };\n"
        "const divmod = fn(a: u32, b: u32): struct { u32, u32 } { return .{ a / b, a % b }; };\n"
        "pub const main = fn(): i32 {\n"
        "    let t = .{ 1, true, \"ab\" };\n"
        "    let p: Pair = .{ 2, false };\n"
        "    let .{ |q|, |r| } = divmod(7, 2);\n"
        "    _ = q + r;\n"
        "    return t.0 + p.0;\n"
        "};\n"};
    CHECK(hover_code(source, {3, 8}) == "let t: struct { i32, bool, [2:0]u8 }");
    CHECK(hover_code(source, {3, 13}) == "struct { i32, bool, [2:0]u8 }");
    CHECK(hover_code(source, {4, 8}) == "let p: struct { i32, bool }");
    CHECK(hover_code(source, {4, 19}) == "struct { i32, bool }");
    CHECK(hover_code(source, {5, 12}) == "let q: u32");
    CHECK(hover_code(source, {0, 6}) == "const Pair = struct { i32, bool }");
    CHECK(hover_code(source, {1, 6}) == "const divmod = fn(a: u32, b: u32): struct { u32, u32 }");
    INFO(hover_text(source, {7, 13}));
    CHECK(hover_code(source, {7, 13}) == "0: i32");
}

TEST_CASE("hover shows an anonymous struct by its fields") {
    constexpr std::string_view source{"pub const main = fn(): i32 {\n"
                                      "    let s = .{ .a = 1, .b = true };\n"
                                      "    return s.a;\n"
                                      "};\n"};
    CHECK(hover_code(source, {1, 8}) == "let s: .{ .a: i32, .b: bool }");
    CHECK(hover_code(source, {1, 13}) == ".{ .a: i32, .b: bool }");
    CHECK(hover_code(source, {2, 13}) == "a: i32");
}

TEST_CASE("hover on a capture says what binds it") {
    constexpr std::string_view source{
        "const Color = enum { red, green };\n"
        "pub const main = fn(): i32 {\n"
        "    const items = [_]i32{ 1, 2 };\n"
        "    let mut total: i32 = 0;\n"
        "    for (items, 0..) |item, at| { total += item + @intCast(at); }\n"
        "    const maybe: builtin.Option(i32) = .{ .some = 3 };\n"
        "    if (maybe) |value| { total += value; }\n"
        "    const c: Color = .red;\n"
        "    match (c) { .red |tag| => { _ = tag; }, _ => {} }\n"
        "    return total;\n"
        "};\n"};
    CHECK(hover_text(source, {4, 22}).contains("Element of `items`, in a `for` loop"));
    CHECK(hover_text(source, {4, 28}).contains("Index in `0..`, in a `for` loop"));
    INFO(hover_text(source, {6, 16}));
    CHECK(hover_text(source, {6, 16}).contains("Payload of `maybe`, in `if`"));
    CHECK(hover_text(source, {8, 22}).contains("Bound by a `match` arm on `c`"));
    CHECK_FALSE(hover_text(source, {4, 22}).contains("Bound in"));
}

TEST_CASE("hover shows a number literal's own type") {
    constexpr std::string_view source{"pub const main = fn(): i32 {\n"
                                      "    let wide: i64 = 7;\n"
                                      "    let ratio: f32 = 1.5;\n"
                                      "    let sized = 3u8;\n"
                                      "    let truth = true;\n"
                                      "    _ = wide;\n"
                                      "    _ = ratio;\n"
                                      "    _ = sized;\n"
                                      "    _ = truth;\n"
                                      "    return 0;\n"
                                      "};\n"};
    // An unsuffixed literal is untyped until the store that takes it converts it
    CHECK(hover_code(source, {1, 20}) == "comptime_int");
    CHECK(hover_code(source, {2, 21}) == "comptime_float");
    CHECK(hover_code(source, {3, 16}) == "u8");
    // A keyword, where no literal is, describes the keyword
    CHECK(hover_code(source, {1, 4}) == "let");
}

TEST_CASE("hover reads a generic's parameters and fields as they're declared") {
    constexpr std::string_view source{
        "const identity = fn(comptime T: type, x: T): T {\n"
        "    return x;\n"
        "};\n"
        "const Pair = fn(comptime T: type): type {\n"
        "    return struct { first: T, second: T };\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let p: Pair(i32) = .{ .first = 1, .second = 2 };\n"
        "    return identity(i32, p.first) + @intCast(i32, identity(i64, 2));\n"
        "};\n"};
    // Not the `i32` of the first instance analyzed
    CHECK(hover_code(source, {0, 38}) == "x: T");
    CHECK(hover_code(source, {1, 11}) == "x: T");
    CHECK(hover_code(source, {4, 20}) == "first: T");
    // A use outside the generic has the type its own instance gives it
    CHECK(hover_code(source, {8, 27}) == "first: i32");
}

TEST_CASE("hover reads a bounded parameter as its bound, not as one caller's type") {
    constexpr std::string_view source{
        "const Shape = interface { pub const area = fn(&self): i32; };\n"
        "const Box = struct { w: i32 };\n"
        "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
        "const total = fn(s: &impl Shape): i32 {\n"
        "    return s.area();\n"
        "};\n"
        "pub const main = fn(): i32 {\n"
        "    let b = Box{ .w = 2 };\n"
        "    return total(&b);\n"
        "};\n"};
    CHECK(hover_code(source, {3, 17}) == "s: &impl Shape");
    CHECK(hover_code(source, {4, 11}) == "s: &impl Shape");
}

TEST_CASE("hover shows what a constant evaluated to") {
    constexpr std::string_view source{"pub const LIMIT: i32 = 4 + 6;\n"
                                      "const Mode = enum { fast, small };\n"
                                      "const MODE: Mode = .small;\n"
                                      "const NAME = \"ghoti\";\n"
                                      "const ready = LIMIT > 5;\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    _ = MODE;\n"
                                      "    _ = NAME;\n"
                                      "    _ = ready;\n"
                                      "    return LIMIT;\n"
                                      "};\n"};
    CHECK(hover_code(source, {0, 10}) == "pub const LIMIT: i32 = 10");
    // A use shows it too
    CHECK(hover_code(source, {9, 11}) == "pub const LIMIT: i32 = 10");
    CHECK(hover_code(source, {2, 6}) == "const MODE: Mode = .small");
    CHECK(hover_code(source, {4, 6}) == "const ready: bool = true");
    // A string's bytes aren't shown, only its type
    CHECK_FALSE(hover_code(source, {3, 6}).contains(" = "));
    // A function shows its signature, and a type its body
    CHECK(hover_code(source, {5, 10}) == "pub const main = fn(): i32");
    CHECK(hover_code(source, {1, 6}) == "const Mode = enum {\n    fast,\n    small,\n}");
}

TEST_CASE("hover answers on a name written as a type") {
    constexpr std::string_view source{"/// A box\n"
                                      "const Box = struct { w: i32 };\n"
                                      "pub const widen = fn(b: Box): Box { return b; };\n"};
    const auto                 parameter{hover_text(source, {2, 24})};
    INFO(parameter);
    CHECK(parameter.contains("const Box = struct {\n    w: i32,\n}"));
    CHECK(parameter.contains("A box"));
    CHECK(hover_text(source, {2, 30}) == parameter);
}

TEST_CASE("hover describes `move` where it takes a binding, and not where it is a name") {
    constexpr std::string_view source{"const take = fn(v: i32): void { _ = v; };\n"
                                      "pub const f = fn(x: i32): i32 {\n"
                                      "    take(move x);\n"
                                      "    let move = 1;\n"
                                      "    return move;\n"
                                      "};\n"};

    const auto keyword{hover_text(source, {2, 10})};
    INFO(keyword);
    CHECK(keyword.contains("leaves `x` undefined"));
    CHECK_FALSE(hover_text(source, {4, 12}).contains("leaves `x` undefined"));
}

TEST_CASE("hover on a binding after a move says where it was moved") {
    constexpr std::string_view source{"const take = fn(v: i32): void { _ = v; };\n"
                                      "pub const f = fn(x: i32): i32 {\n"
                                      "    let before = x;\n"
                                      "    take(move x);\n"
                                      "    let mut y: i32 = 1;\n"
                                      "    y = 2;\n"
                                      "    return before + y;\n"
                                      "};\n"
                                      "pub const g = fn(x: i32): i32 {\n"
                                      "    let h = fn(): i32 |move x| { return x; };\n"
                                      "    return h() + x;\n"
                                      "};\n"};

    CHECK_FALSE(hover_text(source, {2, 17}).contains("Moved at line"));
    CHECK_FALSE(hover_text(source, {3, 14}).contains("Moved at line"));
    CHECK_FALSE(hover_text(source, {5, 4}).contains("Moved at line"));
    const auto after{hover_text(source, {10, 17})};
    INFO(after);
    CHECK(after.contains("Moved at line 10"));
}

TEST_CASE("hover answers on the names analysis gives no type, keywords and operators") {
    constexpr std::string_view source{
        "import std;\n"
        "const Shape = interface { pub const area = fn(&self): i32; };\n"
        "const Pair = fn(comptime T: type): type { return struct { first: T }; };\n"
        "const C = builtin.Comparable;\n"
        "pub const main = fn(): i32 {\n"
        "    defer {}\n"
        "    let n: u8 = 3;\n"
        "    let s = \"defer\";\n"
        "    _ = s;\n"
        "    std.io.println(\"{}\", n)!;\n"
        "    return 0;\n"
        "};\n"};

    // An interface's requirement and its receiver
    const auto area{hover_text(source, {1, 36})};
    INFO(area);
    CHECK(area.contains("pub const area = fn(&self): i32"));
    CHECK(area.contains("Required by `Shape`"));
    CHECK(hover_code(source, {1, 47}) == "&self");

    // A generic's parameter in its own signature and where a type goes
    CHECK(hover_code(source, {2, 25}) == "comptime T: type");
    CHECK(hover_code(source, {2, 65}) == "comptime T: type");

    // The module named without an import
    CHECK(hover_code(source, {3, 10}) == "module builtin");

    // A keyword, an integer type and an operator, but not a word in a string
    CHECK(hover_text(source, {5, 4}).contains("when the enclosing block exits"));
    CHECK(hover_text(source, {6, 11}).contains("unsigned integer of `N` bits"));
    CHECK(hover_text(source, {9, 27}).contains("panicking when there's no payload"));
    CHECK_FALSE(hover_text(source, {7, 13}).contains("enclosing block"));

    // An alias of a generic function shows the function it names
    const auto println{hover_text(source, {9, 11})};
    INFO(println);
    CHECK(println.contains("pub const println = fn(comptime fmt: []u8, args...)"));
    CHECK(println.contains("Alias of `println`"));
}

TEST_CASE("hover describes `with` where it's the operator and not where it's a name") {
    constexpr std::string_view source{"const P = struct { pub x: i32, pub with: i32 };\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    let p = P{ .x = 1, .with = 2 };\n"
                                      "    let q = p with .{ .x = 3 };\n"
                                      "    return q.x + q.with;\n"
                                      "};\n"};
    CHECK(hover_text(source, {3, 15}).contains("replacing the values of the fields listed"));
    CHECK_FALSE(hover_text(source, {4, 22}).contains("fields listed"));
}

TEST_CASE(
    "hover inside a generic impl reads it as written, and its uses read the interface's doc") {
    constexpr std::string_view source{
        "const Ext = fn(comptime T: type): type {\n"
        "    return interface {\n"
        "        /// Twice the value.\n"
        "        pub const twice = fn(self, b: T): T;\n"
        "    };\n"
        "};\n"
        "impl(T: type) Ext(T) for T where (@typeInfo(@TypeOf(T)) == .int) {\n"
        "    pub const twice = fn(self, b: T): T { return self + self + b; };\n"
        "}\n"
        "pub const main = fn(): i32 { let x: i32 = 3; return x.twice(1); };\n"};

    // The requirement inside the interface a constructor returns
    const auto required{hover_text(source, {3, 18})};
    INFO(required);
    CHECK(required.contains("pub const twice = fn(self, b: T): T"));
    CHECK(required.contains("Required by `Ext`"));

    // Inside the impl, not the one instance analysis gave it
    const auto implemented{hover_text(source, {7, 14})};
    INFO(implemented);
    CHECK(implemented.contains("pub const twice = fn(self, b: T): T"));
    CHECK(implemented.contains("Twice the value."));
    CHECK(hover_code(source, {7, 25}) == "self: T");
    CHECK(hover_code(source, {7, 31}) == "b: T");

    // A call has its instance's types and the interface's doc
    const auto called{hover_text(source, {9, 54})};
    INFO(called);
    CHECK(called.contains("fn(self: i32, b: i32): i32"));
    CHECK(called.contains("Twice the value."));
}

TEST_CASE("hover on a comparison of structs names the interface method it calls") {
    constexpr std::string_view source{
        "@[derive(builtin.Comparable)]\n"
        "const Point = struct { x: i32 };\n"
        "pub const same = fn(a: Point, b: Point): bool { return a == b and !(a < b); };\n"
        "pub const main = fn(): i32 { return if (1 == 2) 1 else 0; };\n"};
    const auto equal{hover_text(source, {2, 57})};
    INFO(equal);
    CHECK(equal.contains("pub const eq = fn(&self, other: &@This()): bool"));
    CHECK(equal.contains("calls `builtin.PartialEquatable.eq`"));
    CHECK(hover_text(source, {2, 70}).contains("calls `builtin.PartialComparable.partial_cmp`"));
    // Numbers compare natively
    CHECK_FALSE(hover_text(source, {3, 41}).contains("calls"));
}

TEST_CASE("hover inside a generic shows a method and a local as they're written") {
    constexpr std::string_view source{
        "const List = fn(comptime T: type): type {\n"
        "    return struct {\n"
        "        items: []T,\n"
        "        pub const first = fn(&self): T { let item: T = self.items[0]; return item; };\n"
        "    };\n"
        "};\n"
        "pub const main = fn(): i32 { let l = List(i32){ .items = &.{} }; return l.first(); };\n"};
    // Not the `i32` of the one instance analyzed
    CHECK(hover_code(source, {3, 18}) == "pub const first = fn(&self): T");
    CHECK(hover_code(source, {3, 45}) == "let item: T");
    // A call outside the generic has its instance's types
    CHECK(hover_code(source, {6, 74}) == "pub const first = fn(self: &List(i32)): i32");
}

TEST_CASE("hover names an instance by the struct fields its argument changes") {
    constexpr std::string_view source{
        "const Config = struct { safety: bool = true, slab: usize = 64 };\n"
        "const Pool = fn(comptime c: Config): type { return struct { n: usize }; };\n"
        "pub const main = fn(): i32 {\n"
        "    let plain: Pool(.{}) = .{ .n = 1 };\n"
        "    let fast: Pool(.{ .safety = false, .slab = 64 }) = .{ .n = 2 };\n"
        "    return @intCast(plain.n + fast.n);\n"
        "};\n"};
    CHECK(hover_code(source, {3, 8}) == "let plain: Pool(.{})");
    CHECK(hover_code(source, {4, 8}) == "let fast: Pool(.{ .safety = false })");
}

TEST_CASE("an alias without docs of its own takes the docs of what it names") {
    mod::overlay_loader loader;
    CHECK(loader.add("alias_geo.gh",
                     "//! Shapes and their measures.\n"
                     "/// A point in the plane.\n"
                     "pub const Point = struct { x: i32 };\n"
                     "/// The origin.\n"
                     "pub const origin = fn(): Point { return .{ .x = 0 }; };\n"));
    CHECK(loader.add("alias_main.gh",
                     "import \"alias_geo.gh\" as geo;\n"
                     "const shapes = geo;\n"
                     "const P = geo.Point;\n"
                     "/// Our own words.\n"
                     "const O = geo.origin;\n"
                     "const Q = P;\n"
                     "pub const main = fn(): i32 { let p: P = shapes.origin(); _ = Q; return p.x + "
                     "O().x; };\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze("alias_main.gh"))};
    const auto text_at{[&](source_location at) -> std::string {
        const auto hover{lsp::hover_at(
            {.manager = &session->get_manager(), .ctx = &session->get_ctx()}, *module, at)};
        if (!hover) { return {}; }
        return read<std::string>((*hover)["contents"]["value"]);
    }};

    // A module alias reads the module's `//!`, at its declaration and at a use
    CHECK(text_at({1, 6}).contains("Shapes and their measures."));
    CHECK(text_at({6, 40}).contains("Shapes and their measures."));

    // A symbol's alias reads the symbol's `///`, through another alias too
    CHECK(text_at({2, 6}).contains("A point in the plane."));
    CHECK(text_at({6, 36}).contains("A point in the plane."));
    CHECK(text_at({5, 6}).contains("A point in the plane."));
    CHECK(text_at({6, 61}).contains("A point in the plane."));

    // The alias's own `///` wins
    const auto own{text_at({4, 6})};
    INFO(own);
    CHECK(own.contains("Our own words."));
    CHECK_FALSE(own.contains("The origin."));
    CHECK(text_at({6, 77}).contains("Our own words."));
}

TEST_CASE("hover leads with the declaration as its statement writes it") {
    constexpr std::string_view source{"pub const main = fn(): i32 {\n"
                                      "    let mut acc: i32 = 0;\n"
                                      "    let step = 2;\n"
                                      "    const twice = step * 2;\n"
                                      "    acc += twice;\n"
                                      "    return acc;\n"
                                      "};\n"};
    CHECK(hover_code(source, {1, 12}) == "let mut acc: i32");
    CHECK(hover_code(source, {5, 11}) == "let mut acc: i32");
    CHECK(hover_code(source, {2, 8}) == "let step: comptime_int");
    CHECK(hover_code(source, {3, 10}).starts_with("const twice: "));
    // A local says which declaration holds it
    CHECK(hover_text(source, {1, 12}).contains("In `main`"));
}

TEST_CASE("hover always carries the range of the name it describes") {
    constexpr std::string_view source{"pub const LIMIT: i32 = 10;\n"
                                      "pub const main = fn(): i32 { return LIMIT + 1; };\n"};
    const auto                 use = hover_json(source, {1, 39});
    REQUIRE_FALSE(use.is_null());
    CHECK(read<i64>(use["range"]["start"]["line"]) == 1);
    CHECK(read<i64>(use["range"]["start"]["character"]) == 36);
    CHECK(read<i64>(use["range"]["end"]["character"]) == 41);

    // A literal's range is the literal's
    const auto literal = hover_json(source, {1, 44});
    REQUIRE_FALSE(literal.is_null());
    CHECK(read<i64>(literal["range"]["start"]["character"]) == 44);
    CHECK(read<i64>(literal["range"]["end"]["character"]) == 45);
}

TEST_CASE("hover is markdown, or plain text for a client that can't show it") {
    constexpr std::string_view source{"/// The most\n"
                                      "pub const LIMIT: i32 = 10;\n"};
    const auto                 markdown = hover_json(source, {1, 12});
    CHECK(read<std::string>(markdown["contents"]["kind"]) == "markdown");
    CHECK(read<std::string>(markdown["contents"]["value"]) ==
          "```ghoti\npub const LIMIT: i32 = 10\n```\n\n---\n\nThe most");

    const auto plain = hover_json(source, {1, 12}, false);
    CHECK(read<std::string>(plain["contents"]["kind"]) == "plaintext");
    CHECK(read<std::string>(plain["contents"]["value"]) == "pub const LIMIT: i32 = 10\n\nThe most");
}

TEST_CASE("hover says what kind of member a name is and what holds it") {
    constexpr std::string_view source{
        "const Point = struct { x: i32, y: i32 };\n"
        "const Color = enum { red, green };\n"
        "const Shape = interface { pub const area = fn(&self): i32; };\n"
        "const scale = fn(p: Point, by: i32): i32 { return p.x * by; };\n"
        "pub const main = fn(): i32 {\n"
        "    let c: Color = .red;\n"
        "    _ = c;\n"
        "    return scale(.{ .x = 1, .y = 2 }, 3);\n"
        "};\n"};
    const auto field{hover_text(source, {0, 23})};
    INFO(field);
    CHECK(field.contains("x: i32"));
    CHECK(field.contains("Field of `Point`"));
    CHECK(hover_text(source, {3, 27}).contains("Parameter of `scale`"));
    CHECK(hover_text(source, {1, 21}).contains("Variant of `Color`"));
}

TEST_CASE("hover on a field of a type constructor with a defaulted parameter names what holds it "
          "(#1252)") {
    constexpr std::string_view source{
        "const Table = fn(comptime K: type): type {\n"
        "    return struct { items: [4]K, pub const empty: @This() = .{ .items = undefined }; };\n"
        "};\n"
        "const Set = fn(comptime K: type, comptime H: type = u64): type {\n"
        "    return struct {\n"
        "        table: Table(K),\n"
        "        seed: H,\n"
        "        const Self = @This();\n"
        "        pub const with_seed = fn(seed: H): Self {\n"
        "            return .{ .table = .empty, .seed = seed };\n"
        "        };\n"
        "    };\n"
        "};\n"
        "pub const main = fn(): i32 { _ = Set(u8).with_seed(1); return 0; };\n"};
    const auto literal{hover_text(source, {9, 23})};
    INFO(literal);
    CHECK(hover_code(source, {9, 23}) == "table: Table(K)");
    CHECK(literal.contains("Field of `Set`"));
    const auto declared{hover_text(source, {5, 9})};
    INFO(declared);
    CHECK(hover_code(source, {5, 9}) == "table: Table(K)");
    CHECK(declared.contains("Field of `Set`"));
}

TEST_CASE("hover on a type shows its body, layout and the interfaces it implements") {
    constexpr std::string_view source{
        "const Shape = interface { pub const area = fn(&self): i32; };\n"
        "/// A box\n"
        "const Box = struct { w: i32, pub h: u8 };\n"
        "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
        "const Many = struct { a: u8, b: u8, c: u8, d: u8, e: u8, f: u8, g: u8, h: u8, i: u8, "
        "j: u8, k: u8, l: u8, m: u8, n: u8 };\n"
        "pub const main = fn(): i32 {\n"
        "    let b = Box{ .w = 2, .h = 1 };\n"
        "    let m: Many = undefined;\n"
        "    _ = m;\n"
        "    return b.area();\n"
        "};\n"};
    const auto box{hover_text(source, {2, 7})};
    INFO(box);
    CHECK(box.contains("const Box = struct {\n    w: i32,\n    pub h: u8,\n}"));
    CHECK(box.contains("A box"));
    CHECK(box.contains("Size 8 bytes, alignment 4"));
    CHECK(box.contains("Implements `Shape`"));

    const auto shape{hover_code(source, {0, 7})};
    CHECK(shape == "const Shape = interface {\n    pub const area = fn(&self): i32;\n}");

    // A long body is cut
    const auto many{hover_code(source, {4, 7})};
    INFO(many);
    CHECK(many.contains("    l: u8,\n    // 2 more\n}"));
}

TEST_CASE("hover on a local in a generic nothing instantiates shows it as written (#1046)") {
    constexpr std::string_view source{"const gen = fn(x: auto): void {\n"
                                      "    let inner = x;\n"
                                      "    let typed: i32 = 1;\n"
                                      "};\n"
                                      "pub const main = fn(): i32 { return 0; };\n"};
    const auto                 inner{hover_text(source, {1, 8})};
    INFO(inner);
    CHECK(hover_code(source, {1, 8}) == "let inner");
    CHECK(inner.contains("No type yet: nothing has called or instantiated `gen`"));
    CHECK(hover_code(source, {2, 8}) == "let typed: i32");
}

TEST_CASE("hover on a local type shows its layout, and a local constant its value (#1047)") {
    constexpr std::string_view source{"pub const main = fn(): i32 {\n"
                                      "    const L = struct { a: u8, b: u64 };\n"
                                      "    const n = 3 * 4;\n"
                                      "    let l: L = .{ .a = 1, .b = 2 };\n"
                                      "    return n + @intCast(l.b);\n"
                                      "};\n"};
    const auto                 local_type{hover_text(source, {1, 10})};
    INFO(local_type);
    CHECK(local_type.contains("Size 16 bytes, alignment 8"));
    CHECK(hover_code(source, {2, 10}) == "const n: comptime_int = 12");
}

TEST_CASE("hover on a typed pack and a pack of types shows them as written") {
    constexpr std::string_view source{
        "const sum = fn(r: i64...): i64 { return @intCast(r.len); };\n"
        "const count = fn(comptime Ts: type...): usize { return Ts.len; };\n"
        "pub const main = fn(): i32 { return @intCast(sum(1, 2) + @as(i64, count(u8))); };\n"};
    const auto sum{hover_code(source, {0, 7})};
    INFO(sum);
    CHECK(sum.contains("fn(r: i64...): i64"));
    const auto count{hover_code(source, {1, 7})};
    INFO(count);
    CHECK(count.contains("fn(comptime Ts: type...): usize"));
}

TEST_CASE("hover on a memory builtin's buffers shows their types (#1332)") {
    constexpr std::string_view source{
        "const copy = fn(from: []u8, into: []mut u8, fill: u8): void {\n"
        "    @memcpy(into, from);\n"
        "    @memmove(into, from);\n"
        "    @memset(into, fill);\n"
        "};\n"
        "pub const main = fn(): void {\n"
        "    let mut backing: [4]u8 = undefined;\n"
        "    copy(\"abcd\", backing[..], 0);\n"
        "};\n"};
    CHECK(hover_code(source, {1, 12}) == "into: []mut u8");
    CHECK(hover_code(source, {1, 18}) == "from: []u8");
    CHECK(hover_code(source, {2, 19}) == "from: []u8");
    CHECK(hover_code(source, {3, 18}) == "fill: u8");
}

TEST_CASE("hover on an async fn says what a call gives and how large it is") {
    constexpr std::string_view source{"const answer = async fn(): i32 { return 42; };\n"
                                      "const count = gen fn(n: u8): u8 { yield n; };\n"
                                      "pub const main = fn(): void {\n"
                                      "    _ = answer();\n"
                                      "    _ = count(1);\n"
                                      "};\n"};
    const auto                 future{hover_text(source, {0, 7})};
    INFO(future);
    CHECK(hover_code(source, {0, 7}) == "const answer = async fn(): i32");
    CHECK(future.contains("A call gives a future of `i32`, "));
    CHECK(future.contains(" bytes with its frame"));
    const auto generator{hover_text(source, {1, 7})};
    INFO(generator);
    CHECK(generator.contains("A call gives a generator of `u8`, "));
}

TEST_CASE("hover on a function says what its result borrows from, named or not") {
    constexpr std::string_view source{
        "const pick = fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; return x; };\n"
        "const first = fn(xs: []u8, n: usize): &u8 { return &xs[n]; };\n"
        "const count = fn(xs: []u8): usize { return xs.len; };\n"
        "pub const main = fn(): void { _ = pick(&1, &2); _ = first(\"a\", 0); _ = count(\"a\"); "
        "};\n"};
    CHECK(hover_text(source, {0, 7}).contains("The result borrows from `x`"));
    CHECK(hover_text(source, {1, 7}).contains("The result borrows from `xs`"));
    CHECK_FALSE(hover_text(source, {2, 7}).contains("borrows"));
}

TEST_CASE("hover on an async gen fn says a call gives a stream") {
    constexpr std::string_view source{"const items = async gen fn(n: u8): u8 { yield n; };\n"
                                      "pub const main = fn(): void { _ = items(1); };\n"};
    const auto                 stream{hover_text(source, {0, 7})};
    INFO(stream);
    CHECK(stream.contains("A call gives a stream of `u8`, "));
}

TEST_CASE("hover shows an array's unknown length as its parameter, and a computed one as `_`") {
    constexpr std::string_view source{
        "const Shape = interface { pub const area = fn(&self): i32; };\n"
        "const total = fn(comptime T: type, comptime n: usize, xs: [n]T): i32 where T: Shape {\n"
        "    let copy = xs;\n"
        "    let longer: [n + 1]T = undefined;\n"
        "    let last = longer;\n"
        "    return copy[0].area() + last[0].area();\n"
        "};\n"};
    CHECK(hover_code(source, {2, 8}) == "let copy: [n]T");
    CHECK(hover_code(source, {4, 8}) == "let last: [_]T");
}

TEST_CASE("hover on a name a pattern takes out of a type shows what it was declared as") {
    const std::string_view main{
        GENERATE("const .{ .|next| } = L;\npub const main = fn(): i32 { return next(1); };\n",
                 "pub const main = fn(): i32 { const .{ .|next| } = L;\n                  return "
                 "next(1); };\n")};
    const auto source{fmt::format("const L = struct {{\n"
                                  "    /// Adds one\n"
                                  "    pub const next = fn(n: i32): i32 {{ return n + 1; }};\n"
                                  "}};\n{}",
                                  main)};
    CAPTURE(source);
    const auto last{source.rfind("next(")};
    const auto line{source.rfind('\n', last)};
    const auto shown{hover_text(source, {5, last - line - 1})};
    INFO(shown);
    CHECK(shown.contains("fn(i32): i32"));
    CHECK(shown.contains("Adds one"));
    CHECK_FALSE(shown.contains("__ghoti"));
}

} // namespace ghoti::tests
