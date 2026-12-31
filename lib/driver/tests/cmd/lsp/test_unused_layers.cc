#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <gsl/util>
#include <stdx/memory.hh>
#include <stdx/option.hh>

#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/base_layer.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "module/overlay_loader.hh"
#include "module/parse_cache.hh"
#include "support/env.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Each file's diagnostics as text, for the files named `std.gh` or `user.gh`
[[nodiscard]] auto shown(const lsp::analysis_snapshot& snapshot, std::string_view file)
    -> std::string {
    for (const auto& [path, diagnostics] : snapshot.diagnostics()) {
        if (path.filename() == file) { return diagnostics.dump(); }
    }
    return "[]";
}

} // namespace

TEST_CASE("a library's unused names are reported the same over a base layer as without one") {
    // A stand-in std with a name nothing uses, and a program that imports it
    const tempdir dir{"unused_layers"};
    dir.write("std/std.gh", "pub const used = 1;\nconst never_used = 2;\n");
    dir.write("user.gh", "import std;\npub const one = std.used;\n");
    const auto std_file{std::filesystem::weakly_canonical(dir.path / "std" / "std.gh")};
    const auto user_file{std::filesystem::weakly_canonical(dir.path / "user.gh")};

    const auto        held{std::getenv("GHOTI_STDLIB")};
    const std::string previous{held ? held : ""};
    const auto        restore{gsl::finally([&] { set_env("GHOTI_STDLIB", previous); })};
    set_env("GHOTI_STDLIB", std_file.string());

    const auto both_ways{[&](std::vector<std::filesystem::path> roots) {
        const lsp::analysis_inputs inputs{
            .revision = 1, .files = mod::overlay_loader{}, .roots = std::move(roots)};

        mod::parse_cache fresh_cache;
        const auto fresh{UNWRAP(lsp::analysis_snapshot::build(inputs, fresh_cache, std::cerr))};

        mod::parse_cache       base_cache, layered_cache;
        const auto             files{inputs.files};
        auto                   built{UNWRAP(lsp::base_layer::build(files, base_cache, std::cerr))};
        const lsp::shared_base base{built.release()};
        const auto             layered{UNWRAP(lsp::analysis_snapshot::build(
            inputs, layered_cache, std::cerr, stdx::none, base, true))};

        const auto fresh_std{shown(*fresh, "std.gh")};
        INFO("fresh: " << fresh_std);
        INFO("layered: " << shown(*layered, "std.gh"));
        CHECK(shown(*layered, "std.gh") == fresh_std);
        CHECK(shown(*layered, "user.gh") == shown(*fresh, "user.gh"));
        return fresh_std;
    }};

    // Only imported, the library keeps its unused names to itself
    CHECK(both_ways({user_file}) == "[]");
    // Among the files a user has, it reports them
    CHECK(both_ways({user_file, std_file}).contains("'never_used' is never used"));
    // Alone too, when nothing is left for the analysis over the base to check
    CHECK(both_ways({std_file}).contains("'never_used' is never used"));
}

TEST_CASE("std's own tests are analyzed only for a workspace that holds std") {
    // The broken test is in a module that std's own tests import
    const tempdir dir{"library_tests"};
    dir.write("std/std.gh", "pub const used = 1;\ntest \"all\" { import \"other.gh\"; }\n");
    dir.write("std/other.gh", "test \"broken\" { let x: i32 = true; _ = x; }\n");
    const auto std_file{std::filesystem::weakly_canonical(dir.path / "std" / "std.gh")};

    const auto        held{std::getenv("GHOTI_STDLIB")};
    const std::string previous{held ? held : ""};
    const auto        restore{gsl::finally([&] { set_env("GHOTI_STDLIB", previous); })};
    set_env("GHOTI_STDLIB", std_file.string());

    const bool wanted{GENERATE(true, false)};
    const auto config{
        stdx::make_rc<const lsp::analysis_config>(lsp::analysis_config{.library_tests = wanted})};
    const lsp::analysis_inputs inputs{.revision = 1,
                                      .files    = mod::overlay_loader{},
                                      .roots    = {std_file, std_file.parent_path() / "other.gh"},
                                      .config   = config};
    CAPTURE(wanted);

    // An installed std file may be opened before there is a base to analyze it over
    mod::parse_cache alone_cache;
    const auto       alone{UNWRAP(lsp::analysis_snapshot::build(inputs, alone_cache, std::cerr))};
    CHECK(shown(*alone, "other.gh").contains("TYPE_MISMATCH") == wanted);

    mod::parse_cache       base_cache, layered_cache;
    auto                   built{UNWRAP(
        lsp::base_layer::build(mod::overlay_loader{}, base_cache, std::cerr, stdx::none, config))};
    const lsp::shared_base base{built.release()};
    const auto             layered{UNWRAP(
        lsp::analysis_snapshot::build(inputs, layered_cache, std::cerr, stdx::none, base, true))};
    CHECK(shown(*layered, "other.gh").contains("TYPE_MISMATCH") == wanted);
}

} // namespace ghoti::tests
