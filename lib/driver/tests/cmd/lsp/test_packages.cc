#include <array>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/import_completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/navigation.hh"
#include "driver/cmd/lsp/packages.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// A manifest named `name` whose package holds `fields`
[[nodiscard]] auto manifest_of(std::string_view name, std::string_view fields) -> std::string {
    return fmt::format("import build;\n\npub const package: build.Package = .{{\n"
                       "    .name = \"{}\",\n    .version = \"0.1.0\",\n"
                       "    .ghoti = \">=0.4.0\",\n{}\n}};\n",
                       name,
                       fields);
}

constexpr std::string_view LIBRARY{
    R"(    .artifacts = &.{ .{ .name = "lib", .kind = .static_lib, .root = "lib.gh" } },)"};
constexpr std::string_view PROGRAM{
    R"(    .artifacts = &.{ .{ .name = "app", .kind = .exe, .root = "main.gh" } },)"};
constexpr std::string_view ON_COMMON{
    "\n    .dependencies = &.{ .{ .name = \"common\", .path = .some(\"../common\") } },"};
constexpr std::string_view MAIN{
    "import common;\npub const main = fn(): i32 { return common.answer(); };\n"};

// Fills `dir` with a package `app` beside the `common` it depends on, `more` in its manifest
auto fill(const tempdir& dir, std::string_view more = "") -> void {
    dir.write("common/ghoti.gh",
              manifest_of("common-utils",
                          std::string{LIBRARY} + "\n    .features = &.{ .{ .name = \"fast\" } },"));
    dir.write("common/lib.gh",
              "pub const answer = fn(): i32 { return 42; };\n"
              "pub const is_fast = @cfgValue(feature.fast);\n");
    dir.write("app/ghoti.gh", manifest_of("app", fmt::format("{}{}{}", PROGRAM, ON_COMMON, more)));
    dir.write("app/main.gh", MAIN);
}

[[nodiscard]] auto labeled(lsp::json_view items, std::string_view label)
    -> stdx::option<lsp::json> {
    for (const auto item : items) {
        if (item.value("label", "") == label) { return lsp::json{item}; }
    }
    return stdx::none;
}

} // namespace

TEST_CASE("The editor reaches what a package depends on as a build of it does") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_packages"};
    fill(dir);
    const auto main{dir.path / "app" / "main.gh"};

    // With no package the import names nothing
    {
        mod::overlay_loader   loader;
        lsp::analysis_session session{loader, std::cerr, stdx::none, lsp::analysis_config{}};
        CHECK_FALSE(UNWRAP(session.analyze(main))->is_ok());
    }

    const auto loaded{lsp::with_packages({}, dir.path / "app", {}, true)};
    INFO(loaded.problems);
    CHECK(loaded.problems.empty());
    REQUIRE(loaded.config.packages.size() == 2);
    CHECK(loaded.config.packages[0].name == "app");
    CHECK(loaded.config.packages[1].name == "common-utils");

    mod::overlay_loader   loader;
    lsp::analysis_session session{loader, std::cerr, stdx::none, loaded.config};
    const auto            module{UNWRAP(session.analyze(main))};
    CHECK(module->is_ok());

    // The name in the import and a use of it both lead into the dependency's library
    const auto& manager{session.get_manager()};
    const auto  from_import{UNWRAP(lsp::definition_target_at(manager, *module, {0, 8}))};
    CHECK(from_import.name.path.filename() == "lib.gh");
    CHECK(from_import.name.path.parent_path().filename() == "common");
    const auto from_use{UNWRAP(lsp::definition_target_at(manager, *module, {1, 45}))};
    CHECK(from_use.name.path == from_import.name.path);
}

TEST_CASE("The editor's features are the package's, each package with its own") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_features"};
    fill(dir, "\n    .features = &.{ .{ .name = \"turbo\", .enables = &.{\"common/fast\"} } },");
    const std::vector<std::string> turbo{"turbo"};

    const auto off{lsp::with_packages({}, dir.path / "app", {}, true)};
    REQUIRE(off.config.packages.size() == 2);
    CHECK(off.config.packages[0].features.empty());
    CHECK(off.config.packages[1].features.empty());

    const auto on{lsp::with_packages({}, dir.path / "app", turbo, true)};
    INFO(on.problems);
    REQUIRE(on.config.packages.size() == 2);
    CHECK(on.config.packages[0].features == turbo);
    CHECK(on.config.packages[1].features == std::vector<std::string>{"fast"});
    CHECK_FALSE(on.config == off.config);

    // A feature the package doesn't declare is an error where it is read
    dir.write("app/main.gh",
              "pub const a = @cfgValue(feature.turbo);\npub const b = @cfgValue(feature.nope);\n");
    mod::overlay_loader   loader;
    lsp::analysis_session session{loader, std::cerr, stdx::none, on.config};
    const auto            module{UNWRAP(session.analyze(dir.path / "app" / "main.gh"))};
    CHECK(module->printable_diagnostics().size() == 1);

    // One nobody declares can't be turned on, and the package is left out
    const std::vector<std::string> unknown{"warp"};
    const auto                     refused{lsp::with_packages({}, dir.path / "app", unknown, true)};
    CHECK(refused.problems.contains("warp"));
    CHECK(refused.config.packages.empty());
}

TEST_CASE("The editor takes the package's compile-time seed unless its settings name one") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_seed"};
    fill(dir, "\n    .comptime_seed = .some(42),");

    const auto from_manifest{lsp::with_packages({}, dir.path / "app", {}, true)};
    CHECK(from_manifest.config.comptime_seed == stdx::option<u64>{42});

    lsp::analysis_config set{};
    set.comptime_seed = 7;
    const auto from_setting{lsp::with_packages(set, dir.path / "app", {}, true)};
    CHECK(from_setting.config.comptime_seed == stdx::option<u64>{7});
}

TEST_CASE("A workspace without a usable manifest is analyzed as loose files") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_none"};
    dir.write("main.gh", "pub const one = 1;\n");

    lsp::analysis_config config{.cpu = "native"};
    const auto           loose{lsp::with_packages(config, dir.path, {}, true)};
    CHECK(loose.config == config);
    CHECK(loose.problems.empty());
    CHECK(lsp::with_packages(config, {}, {}, true).config == config);

    dir.write("ghoti.gh", manifest_of("app", "    .artifacts = &.{ .{ .name = \"app\" } },"));
    const auto broken{lsp::with_packages(config, dir.path, {}, true)};
    CHECK(broken.config == config);
    CHECK_FALSE(broken.problems.empty());
    // Nothing a terminal would style reaches the editor
    CHECK_FALSE(broken.problems.contains('\x1b'));
    CHECK_FALSE(broken.problems.ends_with('\n'));
}

TEST_CASE("The editor reads C headers with what the package's artifacts and libraries say") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_c"};
    dir.write("zlib/ghoti.gh",
              manifest_of("zlib",
                          "    .artifacts = &.{ .{ .name = \"z\", .kind = .static_lib, .root = "
                          "\"lib.gh\",\n        .c = .{ .include_dirs = &.{\"include\"}, .defines "
                          "= &.{\"Z_SOLO\"} } } },"));
    dir.write("zlib/lib.gh", "pub const one = 1;\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = "
                          "\"main.gh\",\n        .c = .{ .include_dirs = &.{\"vendor\"} } } },\n"
                          "    .dependencies = &.{ .{ .name = \"zlib\", .path = "
                          ".some(\"../zlib\") } },"));
    dir.write("app/main.gh", "pub const one = 1;\n");

    lsp::analysis_config config;
    config.c_headers.include_dirs.emplace_back("mine");
    const auto loaded{lsp::with_packages(config, dir.path / "app", {}, true)};
    INFO(loaded.problems);
    const auto& dirs{loaded.config.c_headers.include_dirs};
    REQUIRE(dirs.size() == 3);
    CHECK(dirs[0] == "mine");
    CHECK(std::filesystem::path{dirs[1]}.filename() == "vendor");
    CHECK(std::filesystem::path{dirs[2]}.parent_path().filename() == "zlib");
    CHECK(loaded.config.c_headers.defines == std::vector<std::string>{"Z_SOLO"});
}

TEST_CASE("A name a dependency declares is offered through the dependency's name") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_completion"};
    fill(dir);
    const auto                 other{dir.path / "app" / "other.gh"};
    constexpr std::string_view source{"pub const two = answ;\n"};
    dir.write("app/other.gh", source);

    const auto            loaded{lsp::with_packages({}, dir.path / "app", {}, true)};
    mod::overlay_loader   loader;
    lsp::analysis_session session{loader, std::cerr, stdx::none, loaded.config};
    const std::array      roots{dir.path / "app" / "main.gh", other};
    CHECK(session.analyze_all(roots).empty());
    const auto module{UNWRAP(session.analyze(other))};

    const auto offered = lsp::importable_completions(
        session.get_manager(), *module, lsp::completion_context_at(source, {0, 20}));
    INFO(offered.dump());
    const auto answer = UNWRAP(labeled(offered, "answer"));
    CHECK(answer.value("insertText", "") == "common.answer");
    CHECK(answer.member("additionalTextEdits")[0].value("newText", "") == "import common;\n");
}

TEST_CASE("The editor follows, offers and writes `import package;`") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_import_package"};
    dir.write("app/ghoti.gh", manifest_of("app", LIBRARY));
    dir.write("app/lib.gh", "pub(package) import util;\npub const depth = 3;\n");
    dir.write("app/util/mod.gh", "pub const clamped = fn(x: i32): i32 { return x; };\n");
    dir.write("app/geo/deep/near.gh", "pub const nearby = 1;\n");
    constexpr std::string_view source{
        "import package;\npub const two = package.util.clamped(package.depth);\n"};
    dir.write("app/geo/deep/one.gh", source);
    dir.write("app/geo/deep/two.gh", "");

    const auto          loaded{lsp::with_packages({}, dir.path / "app", {}, true)};
    mod::overlay_loader loader;
    // Neither is saved: a name the root gains, and a file that has yet to import it
    const auto                 two{dir.path / "app/geo/deep/two.gh"};
    constexpr std::string_view typed{"pub const a = clam;\npub const b = near;\n"};
    REQUIRE(loader.add(two, std::string{typed}));
    REQUIRE(loader.add(dir.path / "app/lib.gh",
                       "pub(package) import util;\npub const added = 1;\npub const depth = 3;\n"));

    lsp::analysis_session session{loader, std::cerr, stdx::none, loaded.config};
    const auto            one{dir.path / "app/geo/deep/one.gh"};
    const std::array      roots{one, two, dir.path / "app/geo/deep/near.gh"};
    CHECK(session.analyze_all(roots).empty());
    const auto& manager{session.get_manager()};
    const auto  module{UNWRAP(session.analyze(one))};
    CHECK(module->is_ok());

    const auto from_import{UNWRAP(lsp::definition_target_at(manager, *module, {0, 9}))};
    CHECK(from_import.name.path.filename() == "lib.gh");
    const auto from_use{UNWRAP(lsp::definition_target_at(manager, *module, {1, 32}))};
    CHECK(from_use.name.path.parent_path().filename() == "util");
    // Where the unsaved text has it
    const auto depth{UNWRAP(lsp::definition_target_at(manager, *module, {1, 47}))};
    CHECK(depth.name.span.start.line == 2);
    CHECK(lsp::hover_at({.manager = &manager, .ctx = &session.get_ctx()}, *module, {0, 9}));

    CHECK(labeled(lsp::import_name_completions(manager, *module), "package"));

    const auto writing{UNWRAP(session.analyze(two))};
    const auto offered =
        lsp::importable_completions(manager, *writing, lsp::completion_context_at(typed, {0, 18}));
    INFO(offered.dump());
    const auto clamped = UNWRAP(labeled(offered, "clamped"));
    CHECK(clamped.value("insertText", "") == "package.util.clamped");
    CHECK(clamped.member("additionalTextEdits")[0].value("newText", "") == "import package;\n");
    // A file beside this one is still imported from there
    const auto beside =
        lsp::importable_completions(manager, *writing, lsp::completion_context_at(typed, {1, 18}));
    const auto nearby = UNWRAP(labeled(beside, "nearby"));
    CHECK(nearby.value("insertText", "") == "near.nearby");
}

TEST_CASE("A name is imported through the package only where that works") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"lsp_package_route"};
    dir.write("tools/root.gh",
              "pub import \"util.gh\" as util;\n"
              "@[cfg(ptr_bits == 1)] pub import \"far.gh\" as far;\n");
    dir.write("tools/util.gh", "pub const clamped = 1;\n");
    dir.write("tools/far.gh", "pub const clampest = 1;\n");
    constexpr std::string_view free{"pub const a = clam;\n"};
    constexpr std::string_view bound{
        "pub const f = fn(package: i32): i32 { return package + clam; };\n"};
    dir.write("tools/in/free.gh", free);
    dir.write("tools/in/bound.gh", bound);
    dir.write("tools/in/gated.gh",
              "@[cfg(ptr_bits == 1)] import \"../far.gh\" as far;\npub const a = clam;\n");

    // A library with no manifest has a root as well
    lsp::analysis_config config{};
    config.modules = {{.name = "tools", .path = dir.path / "tools" / "root.gh"}};
    mod::overlay_loader   loader;
    lsp::analysis_session session{loader, std::cerr, stdx::none, config};
    const std::array      roots{dir.path / "tools/root.gh",
                                dir.path / "tools/util.gh",
                                dir.path / "tools/far.gh",
                                dir.path / "tools/in/free.gh",
                                dir.path / "tools/in/bound.gh",
                                dir.path / "tools/in/gated.gh"};
    CHECK(session.analyze_all(roots).empty());
    const auto inserted{[&](std::string_view file, source_location at, std::string_view label) {
        const auto module{UNWRAP(session.analyze(dir.path / "tools" / "in" / file))};
        const auto offered = lsp::importable_completions(
            session.get_manager(),
            *module,
            lsp::completion_context_at(std::string_view{module->source}, at),
            session.get_ctx());
        INFO(offered.dump());
        const auto found = labeled(offered, label);
        return found ? found->value("insertText", "") : std::string{};
    }};
    CHECK(inserted("free.gh", {0, 18}, "clamped") == "package.util.clamped");
    // The root's import of this one is left out of the build
    CHECK(inserted("free.gh", {0, 18}, "clampest") == "far.clampest");
    // As is this file's own, whose name is no less taken
    CHECK(inserted("gated.gh", {1, 18}, "clamped") == "package.util.clamped");
    CHECK(inserted("gated.gh", {1, 18}, "clampest").empty());
    // A parameter has the name already
    CHECK(inserted("bound.gh", {0, 59}, "clamped") == "util.clamped");
}

TEST_CASE("ghoti lsp offers the names a package's files can import") {
    const tempdir dir{"lsp_package_names"};
    fill(dir);
    lsp_session session{{.workspace = dir.path / "app"}};
    const auto  uri{path_utils::path_to_uri(dir.path / "app" / "other.gh")};
    session.open(uri, "import com$here;\n");
    const auto listed = session.request("textDocument/completion", session.at(uri, "here"));
    const auto items  = listed.member("result").member("items");
    CHECK(labeled(items, "common"));
    CHECK(labeled(items, "package"));
    CHECK(labeled(items, "std"));
}

TEST_CASE("The editor offers no `import package;` where there is none to import") {
    const tempdir dir{"lsp_no_package"};
    dir.write("ghoti.gh", manifest_of("app", LIBRARY));
    dir.write("lib.gh", "pub const a = 1;\n");
    dir.write("loose/ghoti.gh", manifest_of("tests", ""));
    dir.write("loose/one.gh", "pub const a = 1;\n");
    for (const auto& [folder, file] : {std::pair{".", "ghoti.gh"}, std::pair{"loose", "one.gh"}}) {
        const auto            loaded{lsp::with_packages({}, dir.path / folder, {}, true)};
        mod::overlay_loader   loader;
        lsp::analysis_session session{loader, std::cerr, stdx::none, loaded.config};
        const auto            module{UNWRAP(session.analyze(dir.path / folder / file))};
        CAPTURE(file);
        CHECK_FALSE(
            labeled(lsp::import_name_completions(session.get_manager(), *module), "package"));
    }
}

TEST_CASE("ghoti lsp reads the workspace's manifest, and again when it changes on disk") {
    const tempdir dir{"lsp_package_watch"};
    dir.write("common/ghoti.gh", manifest_of("common", LIBRARY));
    dir.write("common/lib.gh", "pub const answer = fn(): i32 { return 42; };\n");
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/main.gh", MAIN);

    lsp_session session{
        {.capabilities = {{"workspace",
                           {{"didChangeWatchedFiles", {{"dynamicRegistration", true}}}}}},
         .workspace    = dir.path / "app"}};
    const auto main{path_utils::path_to_uri(dir.path / "app" / "main.gh")};
    session.open(main, MAIN);
    CHECK(session.diagnostics(main).size() == 1);

    // The dependency the manifest gains is what the import names from then on
    dir.write("app/ghoti.gh", manifest_of("app", std::string{PROGRAM} + std::string{ON_COMMON}));
    const lsp::json change{{"uri", path_utils::path_to_uri(dir.path / "app" / "ghoti.gh")},
                           {"type", 2}};
    session.expect_diagnostics(main);
    session.notify("workspace/didChangeWatchedFiles",
                   lsp::json{{"changes", lsp::json::array({change})}});
    session.await_diagnostics(main);
    CHECK(session.diagnostics(main).empty());

    // One that no longer reads is said once, and what was resolved before it goes
    dir.write("app/ghoti.gh", "import build;\npub const package: build.Package = .{};\n");
    session.expect_diagnostics(main);
    session.notify("workspace/didChangeWatchedFiles",
                   lsp::json{{"changes", lsp::json::array({change})}});
    session.await_diagnostics(main);
    CHECK(session.diagnostics(main).size() == 1);
    const auto shown{session.notifications("window/showMessage")};
    REQUIRE(shown.size() == 1);
    CHECK(shown.front().value("message", "").contains("ghoti.gh"));
}

} // namespace ghoti::tests
