#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "module/overlay_loader.hh"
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

} // namespace ghoti::tests
