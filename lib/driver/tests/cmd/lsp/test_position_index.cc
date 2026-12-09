#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view source{"pub const x = 5;\n"
                                  "pub const y = x + 1;\n"};

} // namespace

TEST_CASE("identifier_at finds a reference and its declaration through the side tables") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto  id{UNWRAP(lsp::identifier_at(*module, {1, 14}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "comptime_int");

    // get_symbol_span resolves to the declared name itself, not the whole `pub const` statement
    const auto def_loc{UNWRAP(lsp::definition_location_at(*module, {1, 14}))};
    CHECK(def_loc.path == module->path);
    CHECK(def_loc.span.start.line == 0);
    CHECK(def_loc.span.start.column == 10);
    CHECK(def_loc.span.end.line == 0);
    CHECK(def_loc.span.end.column == 11);
}

TEST_CASE("hover-style type resolution still works around an unrelated syntax error") {
    // The 3rd statement is a dangling dot-expression and fails to parse
    constexpr std::string_view broken_source{"pub const x = 5;\n"
                                             "pub const y = x + 1;\n"
                                             "pub const broken = y.;\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_partial_error.gh"};
    CHECK(loader.add(path, std::string{broken_source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK_FALSE(module->is_errored());
    CHECK_FALSE(module->parse_diagnostics.empty());

    const auto  id{UNWRAP(lsp::identifier_at(*module, {1, 14}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "comptime_int");

    const auto def_loc{UNWRAP(lsp::definition_location_at(*module, {1, 14}))};
    CHECK(def_loc.span.start.line == 0);
    CHECK(def_loc.span.start.column == 10);
}

TEST_CASE("A local after a statement that fails to parse keeps its type") {
    constexpr std::string_view broken_source{"pub const main = fn(): i32 {\n"
                                             "    let a = 1 +;\n"
                                             "    let b: i32 = 2;\n"
                                             "    return b;\n"
                                             "};\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_broken_body.gh"};
    CHECK(loader.add(path, std::string{broken_source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->parse_diagnostics.size() == 1);

    const auto  id{UNWRAP(lsp::identifier_at(*module, {3, 11}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "i32");
    CHECK(UNWRAP(lsp::definition_location_at(*module, {3, 11})).span.start.line == 2);
}

TEST_CASE("The value before a `.` with no member yet keeps its type") {
    constexpr std::string_view broken_source{"const S = struct { x: i32 };\n"
                                             "pub const main = fn(): i32 {\n"
                                             "    let s: S = .{ .x = 1 };\n"
                                             "    let b = s.;\n"
                                             "    s.\n"
                                             "    return 0;\n"
                                             "};\n"};

    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_dangling_dot.gh"};
    CHECK(loader.add(path, std::string{broken_source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->parse_diagnostics.size() == 2);

    for (const auto at : {source_location{3, 12}, source_location{4, 4}}) {
        const auto  id{UNWRAP(lsp::identifier_at(*module, at))};
        const auto& type{UNWRAP(module->get_sema_type_opt(id))};
        CHECK(type.to_string() == "struct");
    }
}

TEST_CASE("identifier_at returns none off the end of an identifier and off any identifier") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_none.gh"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    CHECK_FALSE(lsp::identifier_at(*module, {1, 15})); // just past `x`
    CHECK_FALSE(lsp::identifier_at(*module, {0, 0}));  // `pub`, not an identifier_expr
}

TEST_CASE("hover-style type resolution works on a struct field declaration's own name") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_struct_field.gh"};
    CHECK(loader.add(path, "pub const S = struct { x: i32 };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // Column 23 lands on the `x` field name itself, inside the struct body
    const auto  id{UNWRAP(lsp::identifier_at(*module, {0, 23}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "i32");
}

TEST_CASE("hover-style type resolution gives an enum enumerator's own name its enum") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_enum_member.gh"};
    CHECK(loader.add(path, "pub const E = enum { RED };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto  id{UNWRAP(lsp::identifier_at(*module, {0, 21}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "enum : i32");
}

TEST_CASE("hover-style type resolution works on a union field declaration's own name") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_union_field.gh"};
    CHECK(loader.add(path, "pub const U = union(enum) { x: i32, y: i32 };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto  id{UNWRAP(lsp::identifier_at(*module, {0, 28}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "i32");
}

TEST_CASE("hover-style type resolution works on a slice's .len member access") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_slice_len.gh"};
    CHECK(loader.add(path, "pub const f = fn(s: []i32): usize { return s.len; };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto  id{UNWRAP(lsp::identifier_at(*module, {0, 45}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "usize");
}

TEST_CASE("hover-style type resolution names the module on an import alias and its uses") {
    mod::overlay_loader         loader;
    const std::filesystem::path helper_path{"helper.gh"};
    const std::filesystem::path main_path{"main.gh"};
    CHECK(loader.add(helper_path, "pub const value = 42;\n"));
    CHECK(loader.add(main_path,
                     "import \"helper.gh\" as helper;\n"
                     "pub const x = helper.value;\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(main_path))};

    const auto  alias_id{UNWRAP(lsp::identifier_at(*module, {0, 25}))};
    const auto& alias_type{UNWRAP(module->get_sema_type_opt(alias_id))};
    CHECK(alias_type.to_string() == "module helper");

    const auto  use_id{UNWRAP(lsp::identifier_at(*module, {1, 17}))};
    const auto& use_type{UNWRAP(module->get_sema_type_opt(use_id))};
    CHECK(use_type.to_string() == "module helper");
}

TEST_CASE("hover-style type resolution shows the null-terminated sentinel on array/slice types") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_null_terminated.gh"};
    CHECK(loader.add(path, "pub const f = fn(s: [:0]u8): void { let l = s; };\n"));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    const auto  id{UNWRAP(lsp::identifier_at(*module, {0, 44}))};
    const auto& type{UNWRAP(module->get_sema_type_opt(id))};
    CHECK(type.to_string() == "[:0]u8");
}

TEST_CASE("hover-style type resolution types a match's captures and their uses") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_match_captures.gh"};
    constexpr std::string_view  pair{
        "    return match (.{ a, b }) { .{ .some(|x|), .some(|&y|) } => x + y, _ => 0 };"};
    constexpr std::string_view one{
        "pub const g = fn(a: O): i32 { return match (a) { .some(|v|) => v, .none => 0 }; };"};
    CHECK(loader.add(path,
                     fmt::format("pub const O = union(enum) {{ none: void, some: i32 }};\n"
                                 "pub const f = fn(a: O, b: O): i32 {{\n{}\n}};\n{}\n",
                                 pair,
                                 one)));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto type_at{[&](u32 line, std::string_view text, std::string_view needle, usize nth) {
        usize at{text.find(needle)};
        for (usize i{0}; i < nth; ++i) { at = text.find(needle, at + 1); }
        const auto id{UNWRAP(lsp::identifier_at(*module, {line, static_cast<u32>(at)}))};
        return UNWRAP(module->get_sema_type_opt(id)).to_string();
    }};

    // Each capture of a match on several values, where it's written and where it's used
    CHECK(type_at(2, pair, "x", 0) == "i32");
    CHECK(type_at(2, pair, "y", 0) == "&i32");
    CHECK(type_at(2, pair, "x", 1) == "i32");
    CHECK(type_at(2, pair, "y", 1) == "&i32");

    // An arm's capture after `=>`
    CHECK(type_at(4, one, "v", 0) == "i32");
    CHECK(type_at(4, one, "v", 1) == "i32");
}

TEST_CASE("hover-style type resolution types a capture clause's entries") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_position_index_capture_clause.gh"};
    constexpr std::string_view clause{"    let get = fn(): i32 |&n, k = n * 2| { return n + k; };"};
    CHECK(loader.add(
        path,
        fmt::format("pub const f = fn(): i32 {{\n    let mut n: i32 = 1;\n{}\n    n = 2;\n    "
                    "return get();\n}};\n",
                    clause)));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto type_at{[&](std::string_view needle) {
        const auto at{static_cast<u32>(clause.find(needle))};
        const auto id{UNWRAP(lsp::identifier_at(*module, {2, at}))};
        return UNWRAP(module->get_sema_type_opt(id)).to_string();
    }};
    CHECK(type_at("n,") == "i32");
    CHECK(type_at("k =") == "i32");
}

} // namespace ghoti::tests
