#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/warnings.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/settings.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view UNUSED_LOCAL{
    "pub const f = fn(): i32 {\n    const spare = 1;\n    return 0;\n};\n"};

// The severity of each diagnostic `uri` has, in order
[[nodiscard]] auto severities(const lsp_session& session, std::string_view uri)
    -> std::vector<i64> {
    const auto       diagnostics = session.diagnostics(uri);
    std::vector<i64> out;
    for (usize i{0}; i < diagnostics.size(); ++i) {
        out.push_back(read<i64>(diagnostics[i]["severity"]));
    }
    return out;
}

constexpr i64 ERROR{1};
constexpr i64 WARNING{2};

} // namespace

TEST_CASE("Settings are read over the defaults, each key left out keeping its value") {
    const lsp::server_settings defaults;
    const auto                 same = defaults.read(lsp::json::object(), {});
    CHECK(same.analysis == defaults.analysis);
    // A workspace names the cache folder its translated C headers are kept in, once
    const auto rooted = defaults.read(lsp::json::object(), "/work");
    CHECK(rooted.analysis->cache_dir == file_cache::local_dir("/work"));
    CHECK(rooted.read(lsp::json::object(), "/work").analysis == rooted.analysis);
    CHECK(same.workspace_file_cap == defaults.workspace_file_cap);

    const lsp::json options{
        {"target", "aarch64-linux-gnu"},
        {"cpu", "native"},
        {"mode", "release_fast"},
        {"modules", {{"lib", "libs/lib.gh"}}},
        {"stdPath", "std/std.gh"},
        {"warnings", {{"all", "error"}, {"unused", "ignore"}, {"no-such-warning", "error"}}},
        {"c",
         {{"includeDirs", lsp::json::array({"inc", "/abs/inc"})},
          {"defines", lsp::json::array({"WIDE=1"})},
          {"std", "c11"},
          {"noSystemIncludes", true}}},
        {"features", lsp::json::array({"fast"})},
        {"defaultFeatures", false},
        {"inlayHints", {{"parameterNames", false}}},
        {"workspace", {{"exclude", lsp::json::array({"build"})}, {"fileCap", 7}}},
        {"format", {{"maxWidth", 80}}}};
    const auto  read = defaults.read(options, "/work");
    const auto& config{*read.analysis};
    CHECK(config.target == std::string{"aarch64-linux-gnu"});
    // A target nothing builds for leaves the one in force alone
    const auto kept = read.read(lsp::json{{"target", "aarch64-linx-gnu"}}, "/work");
    CHECK(kept.analysis->target == std::string{"aarch64-linux-gnu"});
    CHECK(config.cpu == "native");
    CHECK(config.mode == sema::optimize_mode::RELEASE_FAST);
    REQUIRE(config.modules.size() == 1);
    CHECK(config.modules[0].name == "lib");
    CHECK(config.modules[0].path == std::filesystem::path{"/work"} / "libs/lib.gh");
    CHECK(config.std_path == std::filesystem::path{"/work"} / "std/std.gh");
    CHECK(config.warnings.of(sema::error::DEPRECATED_USE) == sema::warning_level::DENY);
    CHECK(config.warnings.of(sema::error::UNUSED_MUT) == sema::warning_level::DENY);
    CHECK(config.warnings.of(sema::error::UNUSED_DECLARATION) == sema::warning_level::ALLOW);
    CHECK(config.c_headers.include_dirs ==
          std::vector<std::string>{(std::filesystem::path{"/work"} / "inc").string(), "/abs/inc"});
    CHECK(config.c_headers.defines == std::vector<std::string>{"WIDE=1"});
    CHECK(config.c_headers.standard == "c11");
    CHECK(config.c_headers.no_system_includes);
    CHECK(read.features == std::vector<std::string>{"fast"});
    CHECK_FALSE(read.default_features);
    CHECK(defaults.default_features);
    CHECK_FALSE(read.inlay_hints.parameter_names);
    CHECK(read.inlay_hints.variable_types);
    CHECK(read.workspace_excludes == std::vector<std::string>{"build"});
    CHECK(read.workspace_file_cap == 7);
    CHECK(read.max_width == 80);

    // `-m`'s spelling works too, and a mode nobody knows keeps the one before
    const lsp::json more{{"modules", lsp::json::array({"other,/abs/other.gh"})},
                         {"mode", "fastest"}};
    const auto      again = read.read(more, "/work");
    REQUIRE(again.analysis->modules.size() == 1);
    CHECK(again.analysis->modules[0].path == std::filesystem::path{"/abs/other.gh"});
    CHECK(again.analysis->mode == sema::optimize_mode::RELEASE_FAST);
}

TEST_CASE("ghoti lsp reads its settings from initializationOptions") {
    lsp_session session{{.initialization_options = {{"warnings", {{"unused", "error"}}}}}};
    const auto  uri{lsp_session::document_uri("settings_init.gh")};
    session.open(uri, UNUSED_LOCAL);
    CHECK(severities(session, uri) == std::vector<i64>{ERROR});
}

TEST_CASE("ghoti lsp asks for its settings, and again when told they changed") {
    lsp_session session{{.capabilities  = {{"workspace", {{"configuration", true}}}},
                         .configuration = {{"warnings", {{"unused", "ignore"}}}}}};
    const auto  uri{lsp_session::document_uri("settings_pull.gh")};
    session.open(uri, UNUSED_LOCAL);
    CHECK(std::ranges::contains(session.server_requests(), "workspace/configuration"));
    CHECK(severities(session, uri).empty());

    session.set_configuration({{"warnings", {{"unused", "error"}}}});
    session.expect_diagnostics(uri);
    session.notify("workspace/didChangeConfiguration", {{"settings", nullptr}});
    session.await_diagnostics(uri);
    CHECK(severities(session, uri) == std::vector<i64>{ERROR});

    // Settings pushed with the notification are used as they are
    session.expect_diagnostics(uri);
    session.notify("workspace/didChangeConfiguration",
                   {{"settings", {{"ghoti", {{"warnings", {{"unused", "warn"}}}}}}}});
    session.await_diagnostics(uri);
    CHECK(severities(session, uri) == std::vector<i64>{WARNING});
}

TEST_CASE("ghoti lsp registers the library modules its settings name, relative to the workspace") {
    tempdir dir{"settings_modules"};
    dir.write("libs/lib.gh", "pub const one = 1;\n");
    lsp_session session{
        {.initialization_options = {{"modules", {{"lib", "libs/lib.gh"}}}}, .workspace = dir.path}};
    const auto uri{path_utils::path_to_uri(dir.path / "main.gh")};
    session.open(uri, "import lib;\npub const two = lib.one + 1;\n");
    CHECK(session.diagnostics(uri).empty());
}

} // namespace ghoti::tests
