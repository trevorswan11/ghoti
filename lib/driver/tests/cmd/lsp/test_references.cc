#include <algorithm>
#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>

#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "module/overlay_loader.hh"
#include "support/test.hh"
#include "types/type.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view source{"pub const x = 5;\n"
                                  "pub const y = x + x;\n"};

} // namespace

TEST_CASE(
    "definition_location_at resolves the same location from a reference and the declaration name") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_references.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Line 1, column 14 lands on the first `x` reference
    const auto from_reference{UNWRAP(lsp::definition_location_at(*module, {1, 14}))};
    // Line 0, column 10 lands on the `x` declaration name itself
    const auto from_declaration{UNWRAP(lsp::definition_location_at(*module, {0, 10}))};

    CHECK(from_reference.span.start.line == 0);
    CHECK(from_reference.span.start.column == 10);
    CHECK(from_reference.span.end.line == 0);
    CHECK(from_reference.span.end.column == 11);
    CHECK(from_reference == from_declaration);
}

TEST_CASE("find_references returns every reference to a definition, not the declaration itself") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_references_multi.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto definition{UNWRAP(lsp::definition_location_at(*module, {0, 10}))};
    const auto refs{lsp::find_references(session->get_manager(), definition)};

    REQUIRE(refs.size() == 2);
    CHECK(refs[0].span.start.line == 1);
    CHECK(refs[0].span.start.column == 14);
    CHECK(refs[1].span.start.line == 1);
    CHECK(refs[1].span.start.column == 18);
}

TEST_CASE("definition_location_at resolves a cross-module `.` access into the imported file") {
    mod::overlay_loader         loader;
    const std::filesystem::path helper_path{"test_xmod_helper.gh"};
    const std::filesystem::path main_path{"test_xmod_main.gh"};
    CHECK(loader.add(helper_path, "pub const value = 42;\n"));
    CHECK(loader.add(main_path,
                     "import \"test_xmod_helper.gh\" as helper;\n"
                     "pub const x = helper.value;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(main_path))};

    // Line 1, column 21 lands on `value` in `helper.value`
    const auto def{UNWRAP(lsp::definition_location_at(*module, {1, 21}))};
    CHECK(def.path == std::filesystem::weakly_canonical(helper_path));
    CHECK(def.span.start.line == 0);
    CHECK(def.span.start.column == 10);
    CHECK(def.span.end.column == 15);

    // find_references searches the whole manager
    const auto refs{lsp::find_references(session->get_manager(), def)};
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].path == std::filesystem::weakly_canonical(main_path));
    CHECK(refs[0].span.start.line == 1);
    CHECK(refs[0].span.start.column == 21);
}

TEST_CASE("definition_location_at resolves a struct field access in the same module") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_field_same_module.gh"};
    CHECK(loader.add(path,
                     "pub const point = struct { x: i32, y: i32 };\n"
                     "pub const p = point{ .x = 1, .y = 2 };\n"
                     "pub const px = p.x;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Line 2, column 17 lands on the `x` in `p.x`
    const auto def{UNWRAP(lsp::definition_location_at(*module, {2, 17}))};
    CHECK(def.path == std::filesystem::weakly_canonical(path));
    CHECK(def.span.start.line == 0);
}

TEST_CASE("definition_location_at resolves a struct field access across an import") {
    mod::overlay_loader         loader;
    const std::filesystem::path helper_path{"test_field_xmod_helper.gh"};
    const std::filesystem::path main_path{"test_field_xmod_main.gh"};
    CHECK(loader.add(helper_path, "pub const point = struct { pub x: i32, pub y: i32 };\n"));
    CHECK(loader.add(main_path,
                     "import \"test_field_xmod_helper.gh\" as helper;\n"
                     "pub const p = helper.point{ .x = 1, .y = 2 };\n"
                     "pub const px = p.x;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(main_path))};

    // Line 2, column 17 lands on the `x` in `p.x`
    const auto def{UNWRAP(lsp::definition_location_at(*module, {2, 17}))};
    CHECK(def.path == std::filesystem::weakly_canonical(helper_path));
    CHECK(def.span.start.line == 0);
}

TEST_CASE("analyze can be called twice on the same session for different entry paths") {
    // Mirrors what document_store's persistent-graph rebuild does
    mod::overlay_loader         loader;
    const std::filesystem::path helper_path{"test_reanalyze_helper.gh"};
    const std::filesystem::path main_path{"test_reanalyze_main.gh"};
    CHECK(loader.add(helper_path, "pub const value = 42;\n"));
    CHECK(loader.add(main_path,
                     "import \"test_reanalyze_helper.gh\" as helper;\n"
                     "pub const x = helper.value;\n"));

    auto session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    CHECK(session->analyze(main_path));                              // pulls helper in as an import
    const auto helper_module{UNWRAP(session->analyze(helper_path))}; // reanalyzed as its own entry
    CHECK_FALSE(helper_module->is_errored());

    const auto definition{UNWRAP(lsp::definition_location_at(*helper_module, {0, 10}))};
    const auto refs{lsp::find_references(session->get_manager(), definition)};
    REQUIRE(refs.size() == 1);
    CHECK(refs[0].path == std::filesystem::weakly_canonical(main_path));
}

TEST_CASE("definition_location_at resolves a type-alias reference to just the alias") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_references_type_alias.gh"};
    CHECK(loader.add(path, "const X = i32;\npub const s = @sizeOf(X);\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto def{UNWRAP(lsp::definition_location_at(*module, {1, 22}))};
    CHECK(def.span.start.line == 0);
    CHECK(def.span.start.column == 6);
    CHECK(def.span.end.line == 0);
    CHECK(def.span.end.column == 7);
}

TEST_CASE("definition_location_at resolves a type alias from its own declaration name") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_references_type_alias_decl.gh"};
    CHECK(loader.add(path, "const X = i32;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto def{UNWRAP(lsp::definition_location_at(*module, {0, 6}))};
    CHECK(def.span.start.column == 6);
    CHECK(def.span.end.column == 7);
}

TEST_CASE("definition_location_at resolves names bound inside patterns") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_nested_pattern_defs.gh"};
    CHECK(loader.add(path, R"(const P = struct { pub x: i32, pub y: i32 };
const O = union(enum) { some: P, none: void };
pub const f = fn(o: O): i32 {
    return match (o) { .some(.{ .x = |ax| }) => ax, .none => 0 };
};
pub const g = fn(p: P): i32 {
    let .{ .x = |gx| } = p;
    return gx;
};
pub const h = fn(ps: [2]P): i32 {
    for (ps) |.{ .y = |hy| }| { return hy; }
    return 0;
};
pub const .{ .x = |MX| } = P{ .x = 1, .y = 2 };
pub const m = MX;
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    SECTION("a match arm's nested capture") {
        const auto def{UNWRAP(lsp::definition_location_at(*module, {3, 48}))};
        CHECK(def.span.start.line == 3);
        CHECK(def.span.start.column == 38);
    }

    SECTION("a destructuring let") {
        const auto def{UNWRAP(lsp::definition_location_at(*module, {7, 11}))};
        CHECK(def.span.start.line == 6);
        CHECK(def.span.start.column == 17);
    }

    SECTION("a for capture's pattern") {
        const auto def{UNWRAP(lsp::definition_location_at(*module, {10, 39}))};
        CHECK(def.span.start.line == 10);
        CHECK(def.span.start.column == 23);
    }

    SECTION("a module-level destructuring") {
        const auto def{UNWRAP(lsp::definition_location_at(*module, {14, 14}))};
        CHECK(def.span.start.line == 13);
        CHECK(def.span.start.column == 19);
    }
}

TEST_CASE("find_references sees a destructured name's uses once each") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_destructure_refs.gh"};
    CHECK(loader.add(path, R"(const P = struct { pub x: i32 };
pub const g = fn(p: P): i32 {
    let .{ .x = |gx| } = p;
    return gx + gx;
};
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto definition{UNWRAP(lsp::definition_location_at(*module, {3, 11}))};
    CHECK(definition.span.start.line == 2);
    CHECK(definition.span.start.column == 17);
    CHECK(definition.span.end.column == 19);
    CHECK(lsp::find_references(session->get_manager(), definition).size() == 2);
}

TEST_CASE("A name taken out of a module leads to its declaration (#1734)") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_module_destructure.gh"};
    CHECK(loader.add("taken_lib.gh", "pub const LIMIT = 4;\npub const Kind = enum { on };\n"));
    CHECK(loader.add(path, R"(import "taken_lib.gh" as lib;
const .{ .|LIMIT|, .Kind = |K| } = lib;
const Local = struct { pub const Item = u8; };
const .{ .|Item| } = Local;
pub const f = fn(k: K): i32 {
    _ = k;
    let n: Item = LIMIT;
    return n + lib.LIMIT;
};
import "taken_lib.gh" as .{ .LIMIT = |MOST| };
const most = MOST;
const Low = enum { gone };
const Both = Low || enum { back };
const .{ .gone = |lost| } = Both;
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto leads{[&](source_location from, std::string_view file, usize line, usize column) {
        INFO(from.line << ":" << from.column);
        const auto def{UNWRAP(lsp::definition_location_at(*module, from))};
        CHECK(def.path.filename() == file);
        CHECK(def.span.start.line == line);
        CHECK(def.span.start.column == column);
    }};
    // The entry's `.` or name is the module's declaration, and the binding is its own
    leads({1, 9}, "taken_lib.gh", 0, 10);
    leads({1, 21}, "taken_lib.gh", 1, 10);
    leads({3, 9}, "test_module_destructure.gh", 2, 33);
    leads({6, 18}, "test_module_destructure.gh", 1, 11);
    leads({4, 20}, "test_module_destructure.gh", 1, 28);
    // An import's names lead the same way
    leads({9, 29}, "taken_lib.gh", 0, 10);
    leads({10, 13}, "test_module_destructure.gh", 9, 38);
    // A variant of an enum `||` made leads to the enum it came from
    leads({13, 10}, "test_module_destructure.gh", 11, 19);
}

TEST_CASE("definition_location_at returns none off any identifier") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_references_none.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    CHECK_FALSE(lsp::definition_location_at(*module, {0, 0})); // `pub`, not an identifier
}

TEST_CASE("definition_location_at resolves `if` / `while` unwrap captures to their declarations") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_unwrap_captures.gh"};
    CHECK(loader.add(path, R"(const R = union(enum) { ok: i32, err: u8 };
impl builtin.Unwrappable for R {
    const Output = i32;
    const Residual = u8;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {
        return match (self) { .ok(|&mut? v|) => .{ .@"continue" = v }, .err(|e|) => .{ .@"break" = e } };
    };
}
pub const f = fn(r: R): i32 {
    if (r) |val| { return val; } else |bad| { return @as(i32, bad); }
};
pub const g = fn(r: R): i32 {
    while (r) |item| { return item; }
    return 0;
};
)"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // `val` is declared at column 12 of line 9 and used at column 27
    const auto val_def{UNWRAP(lsp::definition_location_at(*module, {9, 27}))};
    CHECK(val_def.span.start.line == 9);
    CHECK(val_def.span.start.column == 12);
    // `bad` is declared at column 39 and used at column 63
    const auto bad_def{UNWRAP(lsp::definition_location_at(*module, {9, 63}))};
    CHECK(bad_def.span.start.line == 9);
    CHECK(bad_def.span.start.column == 39);
    // `item` is declared at column 15 of line 12 and used at column 31
    const auto item_def{UNWRAP(lsp::definition_location_at(*module, {12, 31}))};
    CHECK(item_def.span.start.line == 12);
    CHECK(item_def.span.start.column == 15);
}

TEST_CASE(
    "a variable initialized from an anonymous union initializer is not indexed as the field") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_union_init_index.gh"};
    CHECK(loader.add(path,
                     "const U = union(enum) { int: i32, flt: f64 };\n"
                     "pub const main = fn(): i32 {\n"
                     "    let u: U = .{ .int = 3 };\n"
                     "    let g = u;\n"
                     "    return 0;\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // `u` is its own declaration, and its use names it rather than the field `int`
    const auto declaration{UNWRAP(lsp::definition_location_at(*module, {2, 8}))};
    CHECK(declaration.span.start.line == 2);
    CHECK(declaration.span.start.column == 8);
    CHECK(UNWRAP(lsp::definition_location_at(*module, {3, 12})) == declaration);
    const auto declared{module->get_sema_type_opt(UNWRAP(lsp::identifier_at(*module, {2, 8})))};
    REQUIRE(declared);
    CHECK(declared->get_kind() == types::type_kind::UNION);

    // So the field's references which a rename edits, are the initializer's and never the variable
    const auto field{UNWRAP(lsp::definition_location_at(*module, {0, 24}))};
    CHECK(field.span.start.line == 0);
    const auto uses{lsp::find_references(session->get_manager(), field)};
    REQUIRE(uses.size() == 1);
    CHECK(uses.front().span.start == source_location{2, 19});
}

TEST_CASE("a variable initialized from a member constant written `.name` is not indexed as it") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_member_constant_index.gh"};
    CHECK(loader.add(path,
                     "const S = struct { x: i32, pub const empty: S = .{ .x = 0 }; };\n"
                     "pub const main = fn(): i32 {\n"
                     "    let s: S = .empty;\n"
                     "    let t = s;\n"
                     "    return t.x;\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto declaration{UNWRAP(lsp::definition_location_at(*module, {2, 8}))};
    CHECK(declaration.span.start.line == 2);
    CHECK(declaration.span.start.column == 8);
    CHECK(UNWRAP(lsp::definition_location_at(*module, {3, 12})) == declaration);

    // `.empty` itself goes to the constant
    const auto constant{UNWRAP(lsp::definition_location_at(*module, {2, 16}))};
    CHECK(constant.span.start.line == 0);
    CHECK(constant.span.start.column == 37);
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("identifier_at finds a name by its span, and nothing just past it") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_identifier_at.gh"};
    CHECK(loader.add(path,
                     "pub const scale = 2;\n"
                     "pub const area = fn(w: i32, h: i32 = w * scale): i32 { return w * h; };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // `scale` in the default runs from column 41 to 46
    const auto use{UNWRAP(lsp::identifier_at(*module, {1, 41}))};
    CHECK(UNWRAP(lsp::identifier_at(*module, {1, 45})).get_index() == use.get_index());
    CHECK_FALSE(lsp::identifier_at(*module, {1, 46}));
    CHECK_FALSE(lsp::identifier_at(*module, {1, 40}));
    CHECK_FALSE(lsp::identifier_at(*module, {5, 0}));
}

TEST_CASE("reference_index lists each written use once, and none a default's wrapper made up") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_reference_index.gh"};
    CHECK(loader.add(path,
                     "pub const scale = 2;\n"
                     "pub const area = fn(w: i32, h: i32 = w * scale): i32 { return w * h; };\n"
                     "pub const twice = scale + area(1);\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const lsp::reference_index index{session->get_manager()};
    const auto                 scale{UNWRAP(lsp::definition_location_at(*module, {0, 10}))};
    const auto                 uses{index.uses_of(session->get_manager(), scale)};
    REQUIRE(uses.size() == 2);
    CHECK(uses[0].span.start == source_location{1, 41});
    CHECK(uses[1].span.start == source_location{2, 18});

    const auto w{UNWRAP(lsp::definition_location_at(*module, {1, 20}))};
    CHECK(index.uses_of(session->get_manager(), w).size() == 2);
    CHECK(std::ranges::equal(index.uses_of(session->get_manager(), w),
                             lsp::find_references(session->get_manager(), w)));

    const located_span nowhere{.path = path, .span = {{9, 0}, {9, 1}}};
    CHECK(index.uses_of(session->get_manager(), nowhere).empty());
}

TEST_CASE("A name is defined where it's declared whatever position it's written in") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_every_reference.gh"};
    CHECK(loader.add(path,
                     "const Color = enum { red, green };\n"
                     "const Shape = interface {\n"
                     "    pub const area = fn(&self): i32;\n"
                     "    pub const twice = fn(&self): i32 { return self.area() * 2; };\n"
                     "};\n"
                     "const Box = struct { w: i32, c: Color };\n"
                     "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
                     "const U = union(enum) { int: i32, none: void };\n"
                     "pub const main = fn(): i32 {\n"
                     "    let b = Box{ .w = 2, .c = .green };\n"
                     "    let u: U = .{ .int = 3 };\n"
                     "    let n: U = .none;\n"
                     "    let found = blk: { break :blk b.area(); };\n"
                     "    if (b.c == .red) { return b.twice(); }\n"
                     "    _ = u;\n"
                     "    _ = n;\n"
                     "    return found;\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    struct written {
        std::string_view what;
        source_location  use;
        source_location  declared;
    };
    const auto cases{std::to_array<written>({
        {.what = "a struct initializer's field", .use = {9, 18}, .declared = {5, 21}},
        {.what = "its second field", .use = {9, 26}, .declared = {5, 29}},
        {.what = "an implicit variant", .use = {9, 31}, .declared = {0, 26}},
        {.what = "a union initializer's field", .use = {10, 19}, .declared = {7, 24}},
        {.what = "a union's empty field", .use = {11, 16}, .declared = {7, 34}},
        {.what = "a label a break names", .use = {12, 30}, .declared = {12, 16}},
        {.what = "a method an impl gives", .use = {12, 36}, .declared = {6, 31}},
        {.what = "a variant compared against", .use = {13, 16}, .declared = {0, 21}},
        {.what = "a method a default calls", .use = {3, 51}, .declared = {6, 31}},
        {.what = "a `self` parameter", .use = {6, 62}, .declared = {6, 42}},
    })};
    for (const auto& name : cases) {
        INFO(name.what);
        const auto found{lsp::definition_location_at(*module, name.use)};
        REQUIRE(found);
        CHECK(found->span.start == name.declared);
    }

    // Each is listed among the uses of what it names
    const auto uses_of{[&](source_location declared) {
        return lsp::find_references(session->get_manager(),
                                    UNWRAP(lsp::definition_location_at(*module, declared)));
    }};
    CHECK(uses_of({5, 21}).size() == 2);
    CHECK(uses_of({0, 26}).size() == 1);
    CHECK(uses_of({0, 21}).size() == 1);
    CHECK(uses_of({12, 16}).size() == 1);
}

TEST_CASE("A method called through a bound is the interface's, whatever type a caller gives") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_through_bound.gh"};
    CHECK(loader.add(path,
                     "const Shape = interface {\n"
                     "    pub const area = fn(&self): i32;\n"
                     "    pub const twice = fn(&self): i32 { return self.area() * 2; };\n"
                     "};\n"
                     "const Box = struct { w: i32 };\n"
                     "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
                     "const total = fn(comptime T: type, s: &T): i32 where T: Shape {\n"
                     "    return s.area();\n"
                     "};\n"
                     "pub const main = fn(): i32 {\n"
                     "    let b = Box{ .w = 2 };\n"
                     "    return total(Box, &b) + b.twice();\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // `s.area()` names the requirement, not `Box`'s impl of it
    const auto required{UNWRAP(lsp::definition_location_at(*module, {1, 14}))};
    const auto through{UNWRAP(lsp::definition_location_at(*module, {7, 13}))};
    INFO("s.area() is defined at " << through.span.start.line << ":" << through.span.start.column);
    CHECK(through == required);
    const auto uses{lsp::find_references(session->get_manager(), required)};
    CHECK(std::ranges::any_of(
        uses, [](const located_span& use) { return use.span.start == source_location{7, 13}; }));

    // A default called on a value is defined at the default's name
    const auto found{UNWRAP(lsp::definition_location_at(*module, {11, 30}))};
    INFO("b.twice() is defined at " << found.span.start.line << ":" << found.span.start.column);
    CHECK(found.span.start == source_location{2, 14});
}

TEST_CASE("A name written as a type is defined where it's declared and listed as a use") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_type_position.gh"};
    CHECK(loader.add(path,
                     "const Box = struct { w: i32 };\n"
                     "const widen = fn(b: Box): Box { return b; };\n"
                     "pub const main = fn(): i32 {\n"
                     "    let b: Box = .{ .w = 1 };\n"
                     "    return widen(b).w;\n"
                     "};\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto declared{UNWRAP(lsp::definition_location_at(*module, {0, 6}))};
    for (const source_location written : {source_location{1, 20}, {1, 26}, {3, 11}}) {
        INFO(written.line << ":" << written.column);
        CHECK(UNWRAP(lsp::definition_location_at(*module, written)) == declared);
    }

    const auto uses{lsp::find_references(session->get_manager(), declared)};
    REQUIRE(uses.size() == 3);
    CHECK(uses[0].span.start == source_location{1, 20});
    CHECK(uses[1].span.start == source_location{1, 26});
    CHECK(uses[2].span.start == source_location{3, 11});
}

} // namespace ghoti::tests
