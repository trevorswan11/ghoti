#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <gsl/util>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/base_layer.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "module/overlay_loader.hh"
#include "module/parse_cache.hh"
#include "support/env.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// A function whose two probes use its parameter, one in a block that doesn't compile
constexpr std::string_view SOURCE{"const Point = struct { x: i32, y: i32 };\n"
                                  "pub const total = fn(p: &Point): i32 {\n"
                                  "    const adds = @compiles({\n"
                                  "        let sum = p.x + p.y;\n"
                                  "        _ = sum;\n"
                                  "    });\n"
                                  "    const codes = @compileErrors({\n"
                                  "        let wrong: bool = p.x;\n"
                                  "        _ = missing + 1;\n"
                                  "        let spare = 2;\n"
                                  "    });\n"
                                  "    return if (adds and codes.len == 2) p.x else 0;\n"
                                  "};\n"};

// Whether `refs` holds a reference starting at `line`, `column`
[[nodiscard]] auto holds(const auto& refs, usize line, usize column) -> bool {
    return std::ranges::any_of(refs, [&](const auto& ref) {
        return ref.span.start.line == line && ref.span.start.column == column;
    });
}

} // namespace

TEST_CASE("A probe's block reports nothing: not its errors, nor what it leaves unused") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_probes_quiet.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    CHECK(module->is_ok());
    CHECK(lsp::to_lsp_diagnostics(*module).empty());
}

TEST_CASE("A name used in a probe's block resolves to its declaration, and is one of its uses") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_probes_names.gh"};
    CHECK(loader.add(path, std::string{SOURCE}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};

    // The parameter `p`, from its declaration and from a use inside each block
    const auto declared{UNWRAP(lsp::definition_location_at(*module, {1, 21}))};
    CHECK(UNWRAP(lsp::definition_location_at(*module, {3, 18})) == declared);
    CHECK(UNWRAP(lsp::definition_location_at(*module, {7, 26})) == declared);

    const auto uses{lsp::find_references(session->get_manager(), declared)};
    CHECK(holds(uses, 3, 18));
    CHECK(holds(uses, 3, 24));
    CHECK(holds(uses, 7, 26));
    CHECK(holds(uses, 11, 40));

    // The field `x`, which only analysis ties to a use
    const auto field{UNWRAP(lsp::definition_location_at(*module, {0, 23}))};
    CHECK(UNWRAP(lsp::definition_location_at(*module, {3, 20})) == field);
    const auto reads{lsp::find_references(session->get_manager(), field)};
    CHECK(holds(reads, 3, 20));
    CHECK(holds(reads, 7, 28));
    CHECK(holds(reads, 11, 42));
}

TEST_CASE("A code a probe gives is found by its uses over a base layer as without one") {
    const tempdir dir{"probe_layers"};
    dir.write("std/std.gh", "pub const used = 1;\n");
    dir.write("user.gh",
              "import std;\n"
              "pub const FOUND = @compileErrors({ let a: i32 = \"s\"; _ = a; });\n"
              "pub const same = FOUND.len == std.used and FOUND[0] == .type_mismatch;\n"
              "pub const other = FOUND[0] != .type_mismatch;\n");
    const auto std_file{std::filesystem::weakly_canonical(dir.path / "std" / "std.gh")};
    const auto user_file{std::filesystem::weakly_canonical(dir.path / "user.gh")};

    const auto        held{std::getenv("GHOTI_STDLIB")};
    const std::string previous{held ? held : ""};
    const auto        restore{gsl::finally([&] { set_env("GHOTI_STDLIB", previous); })};
    set_env("GHOTI_STDLIB", std_file.string());

    // The uses of the variant the first `.type_mismatch` names
    const auto                 uses_in{[&](lsp::analysis_snapshot& snapshot) {
        const auto& module{UNWRAP(snapshot.module_of(user_file))};
        const auto  variant{lsp::definition_location_at(snapshot.manager(), module, {2, 58})};
        REQUIRE(variant);
        return snapshot.references().uses_of(snapshot.manager(), *variant).size();
    }};
    const lsp::analysis_inputs inputs{
        .revision = 1, .files = mod::overlay_loader{}, .roots = {user_file}};

    mod::parse_cache fresh_cache;
    const auto       fresh{UNWRAP(lsp::analysis_snapshot::build(inputs, fresh_cache, std::cerr))};
    CHECK(uses_in(*fresh) == 2);

    mod::parse_cache       base_cache, layered_cache;
    const auto             files{inputs.files};
    auto                   built{UNWRAP(lsp::base_layer::build(files, base_cache, std::cerr))};
    const lsp::shared_base base{built.release()};
    const auto             layered{UNWRAP(
        lsp::analysis_snapshot::build(inputs, layered_cache, std::cerr, stdx::none, base, true))};
    CHECK(uses_in(*layered) == 2);
}

} // namespace ghoti::tests
