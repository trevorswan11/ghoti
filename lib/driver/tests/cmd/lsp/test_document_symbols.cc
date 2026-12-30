#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"
#include "helpers/json_read.hh"
#include "module/overlay_loader.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view source{"pub const X = 5;\n"
                                  "let mut y = 1;\n"
                                  "const add = fn(a: i32, b: i32): i32 { return a + b; };\n"
                                  "const Point = struct { x: i32, py: i32 };\n"
                                  "const Color = enum { RED, GREEN, BLUE };\n"};

} // namespace

TEST_CASE("document_symbols outlines every top-level declaration with the right kind") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_document_symbols.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto symbols = lsp::document_symbols(*module);
    REQUIRE(symbols.size() == 5);

    CHECK(symbols[0]["name"] == "X");
    CHECK(symbols[0]["kind"] == 14); // Constant

    CHECK(symbols[1]["name"] == "y");
    CHECK(symbols[1]["kind"] == 13); // Variable

    CHECK(symbols[2]["name"] == "add");
    CHECK(symbols[2]["kind"] == 12); // Function

    CHECK(symbols[3]["name"] == "Point");
    CHECK(symbols[3]["kind"] == 23); // Struct

    CHECK(symbols[4]["name"] == "Color");
    CHECK(symbols[4]["kind"] == 10); // Enum
}

namespace {

constexpr std::string_view TREE{
    "import std;\n"
    "const Shape = interface { pub const area = fn(&self): i32; Unit: type; };\n"
    "const Box = struct { w: i32, pub const new = fn(w: i32): Box { return .{ .w = w }; }; };\n"
    "impl Shape for Box { pub const Unit = i32; pub const area = fn(&self): i32 { return self.w; "
    "}; }\n"
    "const Color = enum { red = 1, green };\n"
    "const Value = union(enum) { int: i32, flt: f64 };\n"
    "const Raw = extern union { a: u32, b: f32 };\n"
    "const List = fn(comptime T: type): type { return struct { items: []T, pub const count = "
    "fn(&self): usize { return self.items.len; }; }; };\n"
    "@[deprecated(\"use Box\")]\n"
    "const OldBox = Box;\n"
    "test Box \"makes one\" { _ = Box.new(1); }\n"};

// The outline entry named `name` among `nodes`
[[nodiscard]] auto named(const std::vector<lsp::outline_node>& nodes, std::string_view name)
    -> const lsp::outline_node& {
    const auto found{std::ranges::find(nodes, name, &lsp::outline_node::name)};
    REQUIRE(found != nodes.end());
    return *found;
}

[[nodiscard]] auto children_named(const lsp::outline_node& node) -> std::vector<std::string> {
    std::vector<std::string> names;
    names.reserve(node.children.size());
    for (const auto& child : node.children) { names.emplace_back(child.name); }
    return names;
}

} // namespace

TEST_CASE("document symbols are a tree with each kind of declaration and what it holds") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_document_symbols_tree.gh"};
    CHECK(loader.add(path, std::string{TREE}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto outline{lsp::outline_of(*module)};

    CHECK(named(outline, "std").kind == lsp::symbol_kind::MODULE);

    const auto& shape{named(outline, "Shape")};
    CHECK(shape.kind == lsp::symbol_kind::INTERFACE);
    CHECK(named(shape.children, "area").kind == lsp::symbol_kind::METHOD);
    CHECK(named(shape.children, "area").detail == "fn(&self): i32");
    CHECK(named(shape.children, "Unit").kind == lsp::symbol_kind::TYPE_PARAMETER);

    const auto& box{named(outline, "Box")};
    CHECK(box.kind == lsp::symbol_kind::STRUCT);
    CHECK(children_named(box) == std::vector<std::string>{"w", "new"});
    CHECK(named(box.children, "w").kind == lsp::symbol_kind::FIELD);
    CHECK(named(box.children, "w").detail == "i32");
    CHECK(named(box.children, "new").kind == lsp::symbol_kind::FUNCTION);

    const auto& impl{named(outline, "impl Shape for Box")};
    CHECK(children_named(impl) == std::vector<std::string>{"Unit", "area"});
    CHECK(named(impl.children, "area").kind == lsp::symbol_kind::METHOD);

    const auto& color{named(outline, "Color")};
    CHECK(color.kind == lsp::symbol_kind::ENUM);
    CHECK(named(color.children, "red").kind == lsp::symbol_kind::ENUM_MEMBER);
    CHECK(named(color.children, "red").detail == "1");

    // A tagged union reads as an enum of its fields, an untagged one as a struct
    CHECK(named(outline, "Value").kind == lsp::symbol_kind::ENUM);
    CHECK(named(outline, "Value").detail == "union(enum)");
    CHECK(named(outline, "Raw").kind == lsp::symbol_kind::STRUCT);
    CHECK(named(outline, "Raw").detail == "union");

    // A type constructor holds the type it returns
    const auto& list{named(outline, "List")};
    CHECK(list.kind == lsp::symbol_kind::CLASS);
    CHECK(list.detail == "fn(comptime T: type): type");
    CHECK(children_named(list) == std::vector<std::string>{"items", "count"});

    CHECK(named(outline, "OldBox").deprecated);
    CHECK(named(outline, "Box makes one").detail == "test");
}

TEST_CASE("workspace symbols include members with the declaration holding them") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_workspace_members.gh"};
    CHECK(loader.add(path, std::string{TREE}));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto entries{lsp::module_workspace_symbols(*module)};

    const auto entry{[&](std::string_view name, std::string_view container) {
        return std::ranges::any_of(entries, [&](const auto& found) {
            return found.name == name && found.container == container;
        });
    }};
    CHECK(entry("Box", ""));
    CHECK(entry("new", "Box"));
    CHECK(entry("w", "Box"));
    CHECK(entry("red", "Color"));
    CHECK(entry("area", "impl Shape for Box"));
    CHECK(entry("count", "List"));
    // Imports and tests aren't jumped to by name
    CHECK_FALSE(entry("std", ""));
    CHECK_FALSE(std::ranges::any_of(
        entries, [](const auto& found) { return found.name.contains("makes one"); }));
}

TEST_CASE("document_symbols lists what a destructuring binds, not its hidden value") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_document_symbols_destructure.gh"};
    CHECK(loader.add("taken.gh", "pub const c = 1;\n"));
    CHECK(loader.add(path,
                     "import \"taken.gh\" as .{ .c = |C| };\n"
                     "const P = struct { pub x: i32, pub y: i32 };\n"
                     "pub const .{ .x = |A|, .y = |B| } = P{ .x = 1, .y = 2 };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto symbols = lsp::document_symbols(*module);
    const auto names{[&] {
        std::vector<std::string> out;
        for (const auto& symbol : symbols) { out.emplace_back(read<std::string>(symbol["name"])); }
        return out;
    }()};
    CHECK(std::ranges::contains(names, "A"));
    CHECK(std::ranges::contains(names, "B"));
    CHECK(std::ranges::contains(names, "C"));
    CHECK_FALSE(std::ranges::any_of(
        names, [](const std::string& name) { return name.starts_with("__ghoti"); }));
}

TEST_CASE("document_symbols selectionRange lands on the name; range covers the whole statement") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_document_symbols_range.gh"};
    CHECK(loader.add(path, "pub const X = 5;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto symbols = lsp::document_symbols(*module);
    REQUIRE(symbols.size() == 1);

    const auto& selection{symbols[0]["selectionRange"]};
    CHECK(selection["start"]["character"] == 10);
    CHECK(selection["end"]["character"] == 11);

    // The full statement range starts at `pub` and extends past the name
    const auto& range{symbols[0]["range"]};
    CHECK(range["start"]["character"] == 0);
    CHECK(read<usize>(range["end"]["character"]) > read<usize>(selection["end"]["character"]));
}

TEST_CASE("A negative impl is outlined with its `!`") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_document_symbols_negative.gh"};
    CHECK(loader.add(path,
                     "const Shape = interface { pub const area = fn(&self): i32; };\n"
                     "const Blob = struct { w: i32 };\n"
                     "impl !Shape for Blob {}\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto outline{lsp::outline_of(*module)};
    CHECK(named(outline, "impl !Shape for Blob").children.empty());
}

} // namespace ghoti::tests
