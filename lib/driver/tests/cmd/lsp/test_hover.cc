#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The hover text at `target` in `source`, empty when there's no hover
[[nodiscard]] auto hover_text(std::string_view source, source_location target) -> std::string {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_hover.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto hover{
        lsp::hover_at(session->get_manager(), session->get_ctx().user_type_names, *module, target)};
    if (!hover) { return {}; }
    return read<std::string>((*hover)["contents"]["value"]);
}

} // namespace

TEST_CASE("hover names a builtin declaration by its std path where std is imported") {
    const auto with_std{hover_text("import std;\n"
                                   "pub const C = builtin.Comparable;\n",
                                   {1, 25})};
    INFO(with_std);
    CHECK(with_std.contains("std.cmp.Comparable: type"));
    CHECK(with_std.contains("Defined in `builtin` as `builtin.Comparable`"));

    const auto without{hover_text("pub const C = builtin.Comparable;\n", {0, 25})};
    INFO(without);
    CHECK(without.contains("Comparable: type"));
    CHECK_FALSE(without.contains("std.cmp.Comparable: type"));
    CHECK_FALSE(without.contains("Defined in `builtin`"));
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
    const auto text{hover_text(R"(const V = struct { a: u32 };
pub const main = fn(): i32 {
    let vs = [_]mut V{ .{ .a = 1 } };
    let p = vs[0];
    return @intCast(p.a);
};
)",
                               {3, 8})};
    INFO(text);
    CHECK(text == "V");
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
        session->get_manager(), session->get_ctx().user_type_names, *module, {7, 15})};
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
    CHECK(hover_text(source, {3, 18}) == "i32");
    CHECK(hover_text(source, {3, 35}) == "i32");
    CHECK(hover_text(source, {4, 16}) == "i32");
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
    CHECK(hover_text(source, {1, 20}) == "comptime_int");
    CHECK(hover_text(source, {2, 21}) == "comptime_float");
    CHECK(hover_text(source, {3, 16}) == "u8");
    // Nothing answers on a keyword, where no literal is
    CHECK(hover_text(source, {1, 4}).empty());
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
    CHECK(hover_text(source, {0, 38}) == "T");
    CHECK(hover_text(source, {1, 11}) == "T");
    CHECK(hover_text(source, {4, 20}) == "T");
    // A use outside the generic has the type its own instance gives it
    CHECK(hover_text(source, {8, 27}) == "i32");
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
    CHECK(hover_text(source, {3, 17}) == "&impl Shape");
    CHECK(hover_text(source, {4, 11}) == "&impl Shape");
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
    CHECK(hover_text(source, {0, 10}) == "i32 = 10");
    // A use shows it too
    CHECK(hover_text(source, {9, 11}) == "i32 = 10");
    CHECK(hover_text(source, {2, 6}) == "Mode = .small");
    CHECK(hover_text(source, {4, 6}) == "bool = true");
    // A string's bytes aren't shown, only its type
    CHECK_FALSE(hover_text(source, {3, 6}).contains(" = "));
    // A function and a type have no value to show
    CHECK_FALSE(hover_text(source, {5, 10}).contains(" = "));
    CHECK(hover_text(source, {1, 6}) == "type");
}

TEST_CASE("hover answers on a name written as a type") {
    constexpr std::string_view source{"/// A box\n"
                                      "const Box = struct { w: i32 };\n"
                                      "pub const widen = fn(b: Box): Box { return b; };\n"};
    const auto                 parameter{hover_text(source, {2, 24})};
    INFO(parameter);
    CHECK(parameter.contains("Box: type"));
    CHECK(parameter.contains("A box"));
    CHECK(hover_text(source, {2, 30}) == parameter);
}

} // namespace ghoti::tests
