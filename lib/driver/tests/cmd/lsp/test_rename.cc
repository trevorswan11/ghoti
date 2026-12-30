#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <tuple>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/rename_edits.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SOURCE{
    "/// Uses `Shape` and `Box`.\n"
    "const Shape = interface { pub const area = fn(&self): i32; };\n"
    "/// A `Box` with width `w`.\n"
    "const Box = struct {\n"
    "    w: i32,\n"
    "    pub const new = fn(w: i32): Box { return .{ .w = w }; };\n"
    "};\n"
    "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
    "const Color = enum { red, green };\n"
    "const Pair = fn(comptime T: type): type { return struct { a: T, b: T }; };\n"
    "const total = fn(s: &impl Shape): i32 { return s.area(); };\n"
    "pub const main = fn(xs: []i32): i32 {\n"
    "    let b = Box.new(2);\n"
    "    let c: Color = .red;\n"
    "    let p: Pair(i32) = .{ .a = 1, .b = 2 };\n"
    "    let w = @field(b, \"w\");\n"
    "    const r = blk: { break :blk b.area(); };\n"
    "    let n: i32 = @intCast(xs.len);\n"
    "    return total(&b) + p.a + w + r + n + (if (c == Color.green) 1 else 0);\n"
    "};\n"};

// Where the `nth` whole word `word` starts in `text`
[[nodiscard]] auto position_of(std::string_view text, std::string_view word, usize nth = 0)
    -> source_location {
    usize line{0};
    usize column{0};
    usize seen{0};
    for (usize i{0}; i < text.size(); ++i) {
        const auto word_char{
            [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }};
        const bool starts{text.substr(i).starts_with(word) && (i == 0 || !word_char(text[i - 1])) &&
                          (i + word.size() == text.size() || !word_char(text[i + word.size()]))};
        if (starts && seen++ == nth) { return {line, column}; }
        if (text[i] == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
    }
    FAIL("no such word");
    return {};
}

// A rename of the `nth` `word` in `SOURCE` to `new_name`: the text after it, or why it's refused
struct outcome {
    std::string text;
    std::string refusal;
    usize       diagnostics{0};
};

[[nodiscard]] auto
rename_in(std::string_view source, std::string_view word, std::string_view new_name, usize nth = 0)
    -> outcome {
    const std::filesystem::path path{"rename_main.gh"};
    mod::overlay_loader         loader;
    CHECK(loader.add(path, std::string{source}));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze(path))};
    const auto&                manager{session->get_manager()};
    const lsp::reference_index references{manager};
    const lsp::relation_index  relations{manager};
    const auto                 target{lsp::rename_target_at(
        manager, references, relations, *module, position_of(source, word, nth), [](const auto&) {
            return true;
        })};
    if (!target) { return {.text = {}, .refusal = target.error()}; }
    if (const auto conflict{lsp::rename_conflict(manager, relations, *target, new_name)}) {
        return {.text = {}, .refusal = *conflict};
    }

    // The renamed program analyzes as cleanly as the original
    mod::overlay_loader renamed_loader;
    std::string         text;
    for (const auto& [file, renamed] : renamed_sources(manager, *target, new_name)) {
        CHECK(renamed_loader.add(file, renamed));
        if (file.filename() == path.filename()) { text = renamed; }
    }
    auto       renamed_session{stdx::make_box<lsp::analysis_session>(renamed_loader, std::cerr)};
    const auto renamed_module{UNWRAP(renamed_session->analyze(path))};
    return {
        .text = text, .refusal = {}, .diagnostics = renamed_module->printable_diagnostics().size()};
}

[[nodiscard]] auto rename(std::string_view word, std::string_view new_name, usize nth = 0)
    -> outcome {
    return rename_in(SOURCE, word, new_name, nth);
}

} // namespace

TEST_CASE("rename takes a type, its uses in type position, its impl and its docs") {
    const auto renamed{rename("Box", "Crate", 2)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK_FALSE(renamed.text.contains("Box"));
    CHECK(renamed.text.contains("/// A `Crate` with width `w`."));
    CHECK(renamed.text.contains("impl Shape for Crate"));
}

TEST_CASE("rename of a type keeps the `&` a parameter takes it by") {
    constexpr std::string_view source{
        "const P = struct { v: i32 };\n"
        "const lt = fn(a: &P, b: &mut P, c: ^P): bool { return a.v < b.v and c.v == 0; };\n"};
    const auto renamed{rename_in(source, "P", "Point")};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK(renamed.text.contains("fn(a: &Point, b: &mut Point, c: ^Point): bool"));
}

TEST_CASE("rename takes a field, its initializers, its accesses and the @field string naming it") {
    const auto renamed{rename("w", "width", 1)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK(renamed.text.contains("width: i32,"));
    CHECK(renamed.text.contains(".{ .width = w }"));
    CHECK(renamed.text.contains("self.width"));
    CHECK(renamed.text.contains("@field(b, \"width\")"));
    // The parameter of the same name is another symbol
    CHECK(renamed.text.contains("fn(w: i32)"));
}

TEST_CASE("rename takes a variant, a type constructor, a generic parameter, a method and a label") {
    for (const auto& [word, new_name, nth] : {std::tuple{"red", "crimson", 0},
                                              std::tuple{"Pair", "Couple", 0},
                                              std::tuple{"T", "U", 0},
                                              std::tuple{"new", "make", 0},
                                              std::tuple{"blk", "outer", 0}}) {
        const auto renamed{rename(word, new_name, static_cast<usize>(nth))};
        INFO(word);
        INFO(renamed.refusal);
        INFO(renamed.text);
        CHECK(renamed.refusal.empty());
        CHECK(renamed.diagnostics == 0);
        CHECK_FALSE(renamed.text.contains(std::string{" "} + word + "("));
    }
}

TEST_CASE("rename of an impl's method renames the interface member and every call") {
    const auto renamed{rename("area", "size", 1)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK_FALSE(renamed.text.contains("area"));
}

TEST_CASE("rename takes a variant into the enums `||` merges it in") {
    constexpr std::string_view source{"const Low = enum { gone };\n"
                                      "const Error = Low || enum { full } || enum { late };\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    let e: Error = .full;\n"
                                      "    let f = Error.gone;\n"
                                      "    return if (e == Error.full and f == .gone) 0 else 1;\n"
                                      "};\n"};

    const auto inlined{rename_in(source, "full", "stuffed")};
    INFO(inlined.refusal);
    INFO(inlined.text);
    CHECK(inlined.diagnostics == 0);
    CHECK_FALSE(inlined.text.contains("full"));

    const auto named{rename_in(source, "gone", "missing")};
    INFO(named.refusal);
    INFO(named.text);
    CHECK(named.diagnostics == 0);
    CHECK_FALSE(named.text.contains("gone"));
}

TEST_CASE("rename refuses a name that would change what another name means") {
    // `b` renamed to `c` would make the later uses of `b` refer to the `c` declared after it
    CHECK_FALSE(rename("b", "c", 1).refusal.empty());
    // A struct can't have two members named `new`
    CHECK(rename("w", "new", 1).refusal.contains("already names"));
}

TEST_CASE("a computed @field name isn't a use of the field, so rename leaves the @field alone") {
    mod::overlay_loader loader;
    const std::string source{"const P = struct { x: i32, y: i32 };\n"
                             "const sum = fn(p: P): i32 {\n"
                             "    let mut total: i32 = 0;\n"
                             "    unroll for (@typeInfo(P).@\"struct\".fields) |f| { total += "
                             "@field(p, f.name); }\n"
                             "    return total;\n"
                             "};\n"
                             "pub const main = fn(): i32 { return sum(.{ .x = 1, .y = 2 }); };\n"};
    CHECK(loader.add("rename_computed.gh", source));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze("rename_computed.gh"))};
    const auto&                manager{session->get_manager()};
    const lsp::reference_index references{manager};
    const lsp::relation_index  relations{manager};
    const auto                 target{lsp::rename_target_at(
        manager, references, relations, *module, position_of(source, "y"), [](const auto&) {
            return true;
        })};
    REQUIRE(target);
    const auto at_field{position_of(source, "field")};
    CHECK(std::ranges::none_of(
        target->names, [&](const auto& name) { return name.span.start.line == at_field.line; }));
}

TEST_CASE("rename refuses names it can't edit every use of") {
    // `.len` on a slice declares nothing a rename knows
    CHECK_FALSE(rename("len", "size").refusal.empty());
}

TEST_CASE("rename refuses an import named by what it imports") {
    mod::overlay_loader loader;
    CHECK(loader.add("rename_import.gh",
                     "import std;\n"
                     "const mem = std.mem;\n"
                     "pub const main = fn(): i32 { return 0; };\n"));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze("rename_import.gh"))};
    const lsp::reference_index references{session->get_manager()};
    const lsp::relation_index  relations{session->get_manager()};
    const auto                 target{lsp::rename_target_at(
        session->get_manager(), references, relations, *module, {1, 13}, [](const auto&) {
            return true;
        })};
    REQUIRE_FALSE(target);
    INFO(target.error());
    CHECK(target.error().contains("alias"));
}

TEST_CASE("rename refuses a name an @cfg condition uses, since conditions aren't indexed") {
    mod::overlay_loader loader;
    CHECK(loader.add("rename_cfg.gh",
                     "pub const ENABLED = true;\n"
                     "@cfg (ENABLED) {\n"
                     "    pub const on = 1;\n"
                     "}\n"
                     "pub const main = fn(): i32 { return @intFromBool(ENABLED); };\n"));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze("rename_cfg.gh"))};
    const lsp::reference_index references{session->get_manager()};
    const lsp::relation_index  relations{session->get_manager()};
    const auto                 target{lsp::rename_target_at(
        session->get_manager(), references, relations, *module, {0, 10}, [](const auto&) {
            return true;
        })};
    REQUIRE_FALSE(target);
    CHECK(target.error().contains("@cfg"));
}

TEST_CASE("rename splits a `.|name|` field once the field and the binding part ways") {
    constexpr std::string_view source{"const P = struct { size: i32, other: i32 };\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    const p = P{ .size = 1, .other = 2 };\n"
                                      "    let .{ .|size| } = p;\n"
                                      "    return size + p.other;\n"
                                      "};\n"};

    // The binding, renamed from a use, keeps the field's name
    const auto binding{rename_in(source, "size", "sz", 3)};
    INFO(binding.refusal);
    INFO(binding.text);
    CHECK(binding.diagnostics == 0);
    CHECK(binding.text.contains("    let .{ .size = |sz| } = p;\n"));
    CHECK(binding.text.contains("    return sz + p.other;\n"));
    CHECK(binding.text.contains("P{ .size = 1, .other = 2 }"));

    // The field keeps the binding's name
    const auto field{rename_in(source, "size", "cap", 0)};
    INFO(field.refusal);
    INFO(field.text);
    CHECK(field.diagnostics == 0);
    CHECK(field.text.contains("struct { cap: i32, other: i32 }"));
    CHECK(field.text.contains("    let .{ .cap = |size| } = p;\n"));
    CHECK(field.text.contains("    return size + p.other;\n"));
}

TEST_CASE("rename takes a name a module-level pattern binds, from its uses") {
    constexpr std::string_view source{"const P = struct { size: i32 };\n"
                                      "const .{ .|size| } = P{ .size = 1 };\n"
                                      "pub const main = fn(): i32 { return size; };\n"};
    const auto                 renamed{rename_in(source, "size", "sz", 3)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK(renamed.text.contains("const .{ .size = |sz| } = P{ .size = 1 };\n"));
    CHECK(renamed.text.contains("return sz;"));
}

TEST_CASE("rename splits a `.|name|` taken out of a type as it does a field's (#1734)") {
    constexpr std::string_view source{"const L = struct { pub const Item = u8; };\n"
                                      "const .{ .|Item| } = L;\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    let x: Item = 1;\n"
                                      "    let y: L.Item = 2;\n"
                                      "    return x + y;\n"
                                      "};\n"};
    const auto                 binding{rename_in(source, "Item", "Kept", 2)};
    INFO(binding.refusal);
    INFO(binding.text);
    CHECK(binding.diagnostics == 0);
    CHECK(binding.text.contains("const .{ .Item = |Kept| } = L;\n"));
    CHECK(binding.text.contains("let x: Kept = 1;"));
    CHECK(binding.text.contains("let y: L.Item = 2;"));

    const auto member{rename_in(source, "Item", "Cell", 0)};
    INFO(member.refusal);
    INFO(member.text);
    CHECK(member.diagnostics == 0);
    CHECK(member.text.contains("struct { pub const Cell = u8; }"));
    CHECK(member.text.contains("const .{ .Cell = |Item| } = L;\n"));
    CHECK(member.text.contains("let y: L.Cell = 2;"));
}

TEST_CASE("rename splits a `.|name|` an import takes (#1749)") {
    const auto renamed{rename_in("import std as .{ .|Option| };\n"
                                 "pub const held: Option(i32) = .some(1);\n",
                                 "Option",
                                 "Maybe",
                                 1)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK(renamed.text == "import std as .{ .Option = |Maybe| };\n"
                          "pub const held: Maybe(i32) = .some(1);\n");
}

TEST_CASE("rename takes a field into the overrides of a `with`") {
    constexpr std::string_view source{"const P = struct { x: i32, y: i32 };\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    const p = P{ .x = 1, .y = 2 };\n"
                                      "    const q = p with .{ .x = 3 };\n"
                                      "    return q.x + q.y;\n"
                                      "};\n"};
    const auto                 renamed{rename_in(source, "x", "left", 0)};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK(renamed.text.contains("    const q = p with .{ .left = 3 };\n"));
    CHECK(renamed.text.contains("    return q.left + q.y;\n"));
}

TEST_CASE("rename reaches the calls in generic methods of a generic impl or type") {
    const auto generic{GENERATE(values<std::string_view>({
        "impl(T: type, n: usize) Shape for [n]T where T: Shape { pub const area = fn(&self, out: "
        "&mut impl Sink): void { for (*self) |&item| { item.area(out); } }; }",
        "impl(T: type) Shape for []T where T: Shape { pub const area = fn(&self, out: &mut impl "
        "Sink): void { for (*self) |&item| { item.area(out); } }; }",
        "const Row = fn(comptime T: type): type where T: Shape { return struct { x: T, pub const "
        "send = fn(&self, out: &mut impl Sink): void { self.x.area(out); }; }; };",
        "impl Shape for bool { pub const area = fn(&self, out: &mut impl Sink): void { let x: i32 "
        "= "
        "3; x.area(out); }; }",
        "const Outer = struct { pub const send = fn(&self, x: &impl Shape, out: &mut impl Sink): "
        "void { x.area(out); }; };",
        "impl(n: usize) Shape for [n]i32 { pub const area = fn(&self, out: &mut impl Sink): void { "
        "self[0].area(out); }; }",
        "impl(n: usize) Shape for @Vector(n, i32) { pub const area = fn(&self, out: &mut impl "
        "Sink): void { self[0].area(out); }; }",
        "const Row = fn(comptime T: type, comptime n: usize): type where T: Shape { if comptime (n "
        "== 0) { return struct { x: T, pub const send = fn(&self, out: &mut impl Sink): void { "
        "self.x.area(out); }; }; } else { return struct { y: T, pub const send = fn(&self, out: "
        "&mut impl Sink): void { self.y.area(out); }; }; } };",
        "const send = fn(x: &auto, out: &mut impl Sink): void where Child(@TypeOf(x)): Shape { "
        "x.area(out); };",
    }))};
    const auto source{fmt::format(
        "const Sink = interface {{ pub const put = fn(&mut self, x: i32): void; }};\n"
        "const Shape = interface {{ pub const area = fn(&self, out: &mut impl Sink): void; }};\n"
        "const Child = fn(comptime R: type): type {{ return @typeInfo(R).reference.child; }};\n"
        "impl Shape for i32 {{ pub const area = fn(&self, out: &mut impl Sink): void {{ "
        "out.put(*self); }}; }}\n"
        "{}\n",
        generic)};
    const auto renamed{rename_in(source, "area", "size")};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK_FALSE(renamed.text.contains("area"));
}

TEST_CASE("rename reaches a generic method of an impl for an integer of any width") {
    const auto renamed{rename_in(
        "const Sink = interface { pub const put = fn(&mut self, x: u32): void; };\n"
        "const Shape = interface { pub const area = fn(&self, out: &mut impl Sink): void; };\n"
        "impl(n: u16) Shape for @Int(.unsigned, n) { pub const area = fn(&self, out: &mut impl "
        "Sink): void { const Bits = @Int(.unsigned, n); let bits: Bits = *self; if comptime (n <= "
        "32) { out.put(bits); } else { out.put(@truncate(bits)); } }; }\n",
        "put",
        "push")};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK_FALSE(renamed.text.contains("put"));
}

TEST_CASE("rename reaches the calls in generic code over an array of any length") {
    const auto  body{GENERATE(values<std::string_view>({
        "for (*xs) |&item| { sum += item.area(); }",
        "for (xs[..], 0..) |&item, i| { sum += item.area(); }",
        "sum += xs[0].area();",
        "if comptime (T == u8) { return 0; } else { sum += xs[0].area(); }",
        "if comptime (n == 0) { sum += xs[1].area(); } else { sum += xs[0].area(); }",
        "if comptime (n > 0 and @sizeOf(T) > 8) { sum += xs[0].area(); }",
        "if comptime (@typeInfo(T) == .int) { sum += xs[0].area(); }",
        "match comptime (n) { 0 => {}, _ => { sum += xs[0].area(); } }",
        "unroll for (0..n) |i| { sum += xs[i].area(); }",
        "let more: [n + 1]T = undefined; sum += more[0].area();",
    }))};
    const auto  header{GENERATE(values<std::string_view>({
        "impl(T: type, n: usize) Shape for [n]T where T: Shape { pub const area = fn(&self): i32 { "
        "let xs = self; BODY }; }",
        "const total = fn(comptime T: type, comptime n: usize, xs: &[n]T): i32 where T: Shape { "
        "BODY };",
    }))};
    std::string generic{header};
    generic.replace(
        generic.find("BODY"), 4, fmt::format("let mut sum: i32 = 0; {} return sum;", body));
    const auto source{fmt::format(
        "const Shape = interface {{ pub const area = fn(&self): i32; }};\n"
        "impl Shape for i32 {{ pub const area = fn(&self): i32 {{ return *self; }}; }}\n"
        "{}\n"
        "pub const main = fn(x: i32): i32 {{ return x.area(); }};\n",
        generic)};
    const auto renamed{rename_in(source, "area", "size")};
    INFO(renamed.refusal);
    INFO(renamed.text);
    CHECK(renamed.diagnostics == 0);
    CHECK_FALSE(renamed.text.contains("area"));
}

} // namespace ghoti::tests
