#include <chrono>
#include <filesystem>
#include <iostream>
#include <sstream>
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
#include "driver/cmd/lsp/packages.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/package.hh"
#include "module/overlay_loader.hh"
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

constexpr std::string_view PROGRAM{
    "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = \"main.gh\" } },\n"
    "    .features = &.{ .{ .name = \"probed\" } },\n"
    "    .script = .some(.{ .root = \"build.gh\", .inputs = &.{\"data.txt\"} }),"};

// A script that writes a module, turns a feature on and says so to whoever builds
constexpr std::string_view SCRIPT{R"(
import std;
import script;

pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("tables.gh", "pub const answer = 40;\n");
    _ = std.io.println("probing for {}", run.profile);
    script.emit(.{ .generated = &.{"tables.gh"}, .features = &.{"probed"} });
};
)"};

constexpr std::string_view MAIN{R"(
import tables;

pub const main = fn(): i32 {
    return tables.answer + (if (@cfgValue(feature.probed)) 2 else 0);
};
)"};

// What running the package in `dir`/app exits with, and what the build said
struct outcome {
    u64         code;
    std::string said;
};

[[nodiscard]] auto ran(const tempdir& dir) -> outcome {
    cmd::packages::options opts{.what = cmd::packages::action::RUN,
                                .from = (dir.path / "app").string()};
    opts.shared.c_headers.no_system_includes = true;
    std::ostringstream said;
    const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
    return {result ? 0 : static_cast<u64>(result.error()), said.str()};
}

// The one answer kept for the script of the package in `dir`/app
[[nodiscard]] auto answer_in(const tempdir& dir) -> std::filesystem::path {
    std::vector<std::filesystem::path> found;
    for (const auto& entry :
         std::filesystem::directory_iterator{dir.path / "app" / ".ghoti-cache" / "script"}) {
        found.emplace_back(entry.path() / "output.gh");
    }
    REQUIRE(found.size() == 1);
    return found.front();
}

} // namespace

TEST_CASE("A package's script generates a module and turns a feature on before it is built") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"script_runs"};
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/build.gh", SCRIPT);
    dir.write("app/data.txt", "one");
    dir.write("app/main.gh", MAIN);

    const auto first{ran(dir)};
    INFO(first.said);
    CHECK(first.code == 42);
    // What it prints ahead of its answer reaches whoever builds
    CHECK(first.said.contains("probing for debug"));

    // Nothing it reads changed, so it isn't run again
    const auto answer{answer_in(dir)};
    const auto before{std::filesystem::last_write_time(answer) - std::chrono::hours{1}};
    std::filesystem::last_write_time(answer, before);
    const auto second{ran(dir)};
    CHECK(second.code == 42);
    CHECK_FALSE(second.said.contains("probing"));
    const bool kept{std::filesystem::last_write_time(answer) == before};
    CHECK(kept);

    // A file it declares as an input changed
    dir.write("app/data.txt", "another");
    const auto third{ran(dir)};
    CHECK(third.code == 42);
    CHECK(third.said.contains("probing for debug"));
    const bool rewritten{std::filesystem::last_write_time(answer) != before};
    CHECK(rewritten);
}

TEST_CASE("A script answers with how the C runtime is linked, which the build reads back") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"script_c_runtime"};
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 42; };\n");
    dir.write("app/data.txt", "");
    // `none` links no runtime, so the folder it names is never looked at
    dir.write("app/build.gh", R"(
import script;

pub const main = fn(args: [][:0]u8): void {
    _ = script.Run.from(args);
    script.emit(.{
        .features = &.{"probed"},
        .link = .{ .c_runtime = .none, .mingw_dir = .some("rt/lib") },
    });
};
)");

    const auto result{ran(dir)};
    INFO(result.said);
    CHECK(result.code == 42);
    const auto answer{path_utils::read_file(answer_in(dir))};
    CHECK(answer.contains(".c_runtime = .none"));
    CHECK(answer.contains(R"(.mingw_dir = .some("rt/lib"))"));
}

TEST_CASE("A script that fails or answers with something else stops the build and says why") {
    const codegen::llvm_scope scope;
    tempdir                   dir{"script_fails"};
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/data.txt", "one");
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 0; };\n");
    const auto script{[&](std::string_view body) {
        dir.write("app/build.gh",
                  fmt::format("import std;\nimport script;\n\n"
                              "pub const main = fn(args: [][:0]u8): i32 {{\n"
                              "    let run = script.Run.from(args);\n    _ = run;\n{}\n}};\n",
                              body));
    }};

    script("    return 3;");
    CHECK(ran(dir).said.contains("The build script of package 'app' failed: it exited with 3"));

    script("    return 0;");
    CHECK(ran(dir).said.contains("it printed nothing"));

    script("    _ = std.io.println(\"all done\");\n    return 0;");
    CHECK(ran(dir).said.contains("what it printed is not a 'build.ScriptOutput'"));

    // A feature the package doesn't declare, and a file it says it wrote but didn't
    script("    script.emit(.{ .features = &.{\"warp\"} });\n    return 0;");
    CHECK(ran(dir).said.contains("Package 'app' has no feature named 'warp', which the build "
                                 "script of package 'app' turns on"));
    script("    script.emit(.{ .generated = &.{\"missing.gh\"} });\n    return 0;");
    CHECK(ran(dir).said.contains("The script didn't write"));
}

TEST_CASE("What a script writes to stderr reaches whoever builds, however much there is") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"script_stderr"};
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/data.txt", "one");
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 7; };\n");
    // About 150 KB, more than a pipe holds on any platform
    dir.write("app/build.gh", R"(
import std;
import script;

pub const main = fn(args: [][:0]u8): void {
    _ = script.Run.from(args);
    for (0..4000) |i| { _ = std.io.eprintln("warning number {} from the script", i); }
    script.emit(.{ .features = &.{"probed"} });
};
)");

    const auto result{ran(dir)};
    CHECK(result.code == 7);
    CHECK(result.said.contains("warning number 0 from the script\n"));
    CHECK(result.said.contains("warning number 3999 from the script\n"));

    // A failing script's stderr is how it says why
    dir.write("app/build.gh", R"(
import std;
import script;

pub const main = fn(args: [][:0]u8): i32 {
    _ = script.Run.from(args);
    _ = std.io.eprintln("no compiler was found");
    return 2;
};
)");
    const auto failed{ran(dir)};
    CHECK(failed.said.contains("no compiler was found"));
    CHECK(failed.said.contains("it exited with 2"));
}

TEST_CASE("A dependency's script runs for the package that depends on it") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"script_dependency"};
    dir.write("common/ghoti.gh",
              manifest_of("common",
                          "    .artifacts = &.{ .{ .name = \"lib\", .kind = .static_lib, .root = "
                          "\"lib.gh\" } },\n    .script = .some(.{ .root = \"build.gh\" }),"));
    dir.write("common/build.gh",
              "import script;\n\npub const main = fn(args: [][:0]u8): void {\n"
              "    let run = script.Run.from(args);\n"
              "    _ = run.write(\"made.gh\", \"pub const value = 7;\\n\");\n"
              "    script.emit(.{ .generated = &.{\"made.gh\"} });\n};\n");
    dir.write("common/lib.gh",
              "import made;\npub const value = fn(): i32 { return made.value; };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = "
                          "\"main.gh\" } },\n    .dependencies = &.{ .{ .name = \"common\", "
                          ".path = .some(\"../common\") } },"));
    dir.write("app/main.gh",
              "import common;\npub const main = fn(): i32 { return common.value(); };\n");
    const auto built{ran(dir)};
    INFO(built.said);
    CHECK(built.code == 7);
}

TEST_CASE("The editor reads what a script last answered, and never runs one") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"script_editor"};
    dir.write("app/ghoti.gh", manifest_of("app", PROGRAM));
    dir.write("app/build.gh", SCRIPT);
    dir.write("app/data.txt", "one");
    dir.write("app/main.gh", MAIN);
    const auto main{dir.path / "app" / "main.gh"};
    const auto analyzes{[&](const lsp::analysis_config& config) {
        mod::overlay_loader   loader;
        lsp::analysis_session session{loader, std::cerr, stdx::none, config};
        return UNWRAP(session.analyze(main))->is_ok();
    }};

    // Before a build there is no answer, so what the script would generate isn't there
    const auto unbuilt{lsp::with_packages({}, dir.path / "app", {}, true)};
    CHECK(unbuilt.problems.empty());
    CHECK_FALSE(std::filesystem::exists(dir.path / "app" / ".ghoti-cache"));
    CHECK_FALSE(analyzes(unbuilt.config));
    // The script is a file of the workspace, and finds the module it imports
    REQUIRE(unbuilt.config.modules.size() == 1);
    CHECK(unbuilt.config.modules.front().name == "script");

    REQUIRE(ran(dir).code == 42);
    const auto built{lsp::with_packages({}, dir.path / "app", {}, true)};
    INFO(built.problems);
    REQUIRE(built.config.packages.size() == 1);
    CHECK(built.config.packages.front().features == std::vector<std::string>{"probed"});
    CHECK(analyzes(built.config));
}

} // namespace ghoti::tests
