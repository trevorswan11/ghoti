#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/package.hh"
#include "ghoti/config.h"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/triple.hh"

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

[[nodiscard]] auto artifacts_of(std::string_view artifacts) -> std::string {
    return fmt::format("    .artifacts = &.{{ {} }},", artifacts);
}

// What `ghoti <command> <file> <flags>` exits with, and what it said
struct outcome {
    u64         code;
    std::string said;
};

[[nodiscard]] auto ghoti(const tempdir&           dir,
                         std::string              command,
                         std::string_view         file,
                         std::vector<std::string> flags = {}) -> outcome {
    std::vector<std::string> argv{"ghoti", std::move(command), (dir.path / file).string()};
    argv.insert(argv.end(), flags.begin(), flags.end());
    const mock_argv    args{std::move(argv)};
    std::ostringstream said;
    clap::parser       parser{args.argc(), args.argv(), said, false};
    auto               parsed{parser.parse()};
    if (!parsed) { return {static_cast<u64>(parsed.error()), said.str()}; }
    const auto result{(*parsed)->execute()};
    return {result ? 0 : static_cast<u64>(result.error()), said.str()};
}

constexpr std::string_view LIB{".{ .name = \"lib\", .kind = .static_lib, .root = \"lib.gh\" }"};
constexpr std::string_view APP{".{ .name = \"app\", .kind = .exe, .root = \"main.gh\" }"};
constexpr std::string_view OTHER{".{ .name = \"other\", .kind = .exe, .root = \"other.gh\" }"};
constexpr std::string_view AGAIN{".{ .name = \"again\", .kind = .exe, .root = \"main.gh\", "
                                 ".required_features = &.{\"wide\"} }"};
constexpr std::string_view CHECKS{".{ .name = \"checks\", .kind = .tests, .root = \"checks.gh\" }"};

} // namespace

TEST_CASE("`import package;` gives the package's library, else its only program") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package"};
    dir.write("lib.gh", "pub const which = 1;\npub const main = fn(): i32 { return 9; };\n");
    dir.write("main.gh", "pub const which = 2;\npub const main = fn(): i32 { return 9; };\n");
    dir.write("other.gh", "pub const which = 3;\npub const main = fn(): i32 { return 9; };\n");
    dir.write("checks.gh",
              "import package;\ntest \"root\" { @assert(package.which == 1); }\n"
              "pub const main = fn(): i32 { return package.which; };\n");
    dir.write("geo/deep/one.gh",
              "import package;\npub const main = fn(): i32 { return package.which; };\n");
    constexpr std::string_view FILE{"geo/deep/one.gh"};

    SECTION("a root there is") {
        const auto [artifacts, which]{GENERATE_COPY(table<std::string, u64>({
            {fmt::format("{}, {}, {}, {}", APP, OTHER, LIB, CHECKS), 1},
            {fmt::format("{}, {}", CHECKS, APP), 2},
            // One root is one program, whether or not the features of each are on
            {fmt::format("{}, {}", APP, AGAIN), 2},
            // The library is another target's, so the program is what there is
            {fmt::format("{}, .{{ .name = \"lib\", .kind = .static_lib, .root = \"lib.gh\", .when "
                         "= .{{ .os = .freestanding }} }}",
                         APP),
             2},
        }))};
        CAPTURE(artifacts);
        dir.write("ghoti.gh",
                  manifest_of("app",
                              artifacts_of(artifacts) +
                                  "\n    .features = &.{ .{ .name = \"wide\" } },"));
        const auto ran{ghoti(dir, "run", FILE)};
        INFO(ran.said);
        CHECK(ran.code == which);
        CHECK(ghoti(dir, "run", "checks.gh").code == which);
    }

    SECTION("no one root") {
        dir.write("ghoti.gh", manifest_of("app", artifacts_of(fmt::format("{}, {}", APP, OTHER))));
        const auto several{ghoti(dir, "analyze", FILE)};
        CHECK(several.code != 0);
        CHECK(several.said.contains("builds 2 executables and no library"));
        CHECK(several.said.contains("app, other"));

        // One whose features are off is counted all the same
        dir.write("ghoti.gh",
                  manifest_of("app",
                              artifacts_of(fmt::format("{}, .{{ .name = \"other\", .kind = .exe, "
                                                       ".root = \"other.gh\", .required_features = "
                                                       "&.{{\"wide\"}} }}",
                                                       APP)) +
                                  "\n    .features = &.{ .{ .name = \"wide\" } },"));
        CHECK(ghoti(dir, "analyze", FILE).said.contains("builds 2 executables and no library"));

        dir.write("ghoti.gh", manifest_of("app", artifacts_of(CHECKS)));
        const auto none{ghoti(dir, "analyze", FILE)};
        CHECK(none.code != 0);
        CHECK(none.said.contains("no root to import"));
    }
}

#if !GHOTI_WINDOWS
TEST_CASE("Two programs whose roots are one file by a link are one root") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_link"};
    dir.write("ghoti.gh", manifest_of("app", artifacts_of(fmt::format("{}, {}", APP, OTHER))));
    dir.write("main.gh", "pub const which = 2;\npub const main = fn(): i32 { return 9; };\n");
    std::filesystem::create_symlink("main.gh", dir.path / "other.gh");
    dir.write("one.gh", "import package;\npub const main = fn(): i32 { return package.which; };\n");
    CHECK(ghoti(dir, "run", "one.gh").code == 2);
}
#endif

TEST_CASE("A generated file outside of the script's folder leaves the files beside it be") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_beside"};
    // In a folder of another package, and in one of none
    // or by another name for either, where a link can be made without rights
    const auto [where, wanted]{GENERATE(table<std::string, u64>(
        {{"app/nested", 5}, {"out", 25}, {"alias", 5}, {"linked file", 25}, {"linked root", 5}}))};
    const bool links{where == "alias" || where.starts_with("linked")};
    if (GHOTI_WINDOWS && links) { return; }
    // Where the file is written, and what the script calls it
    const std::string folder{where == "linked file"   ? "out"
                             : where == "linked root" ? "app/nested"
                                                      : where};
    const std::string named{where == "linked file" ? "app/nested" : folder};
    // The package may be reached by a link too, as the file is by its real path
    const std::string root{where == "linked root" ? "link" : "app"};
    CAPTURE(where);
    dir.write("tide/ghoti.gh",
              manifest_of("tide",
                          artifacts_of(LIB) + "\n    .script = .some(.{ .root = \"build.gh\" }),"));
    dir.write("tide/lib.gh", "import made;\npub const which = 20;\npub const n = made.n;\n");
    dir.write("tide/build.gh",
              fmt::format("import script;\npub const main = fn(args: [][:0]u8): void {{\n"
                          "    _ = script.Run.from(args);\n"
                          "    script.emit(.{{ .generated = &.{{\"{}\"}} }});\n}};\n",
                          (dir.path / named / "made.gh").generic_string()));
    if (where == "alias") {
        std::filesystem::create_directories(dir.path / "app" / "nested");
        std::filesystem::create_directory_symlink(dir.path / "app" / "nested", dir.path / "alias");
    }
    dir.write(fmt::format("{}/made.gh", folder), "import package;\npub const n = package.which;\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          artifacts_of(APP) + "\n    .dependencies = &.{ .{ .name = \"tide\", "
                                              ".path = .some(\"../tide\") } },"));
    dir.write("app/main.gh", "pub const which = 5;\npub const main = fn(): i32 { return 0; };\n");
    dir.write("app/nested/one.gh",
              "import package;\nimport tide;\npub const main = fn(): i32 {\n"
              "    return package.which + (if (tide.n == 20) 20 else 0);\n};\n");
    if (where == "linked root") {
        std::filesystem::create_directory_symlink(dir.path / "app", dir.path / "link");
    } else if (where == "linked file") {
        std::filesystem::create_symlink(dir.path / "out" / "made.gh",
                                        dir.path / "app" / "nested" / "made.gh");
    }
    const auto ran{ghoti(dir, "run", root + "/nested/one.gh")};
    INFO(ran.said);
    CHECK(ran.code == wanted);
}

TEST_CASE("What `import package;` gives has its `pub(package)` names, and not its private ones") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_names"};
    dir.write("ghoti.gh", manifest_of("app", artifacts_of(LIB)));
    // The root imports itself, and the files below import it back
    dir.write("lib.gh",
              "import package;\npub import geo;\npub(package) import util;\n"
              "pub const own = 1;\nconst hidden = 2;\npub const same = package.own;\n");
    dir.write("util/mod.gh", "pub const clamp = fn(x: i32): i32 { return x + 1; };\n");
    dir.write("geo/mod.gh", "import package;\npub const area = package.util.clamp(3);\n");
    dir.write("geo/one.gh",
              "import package as pk;\nimport package as .{ .|own|, .util = .{ .|clamp| } };\n"
              "pub const main = fn(): i32 {\n"
              "    return pk.geo.area + clamp(pk.same) + own;\n};\n");
    dir.write("geo/two.gh",
              "import package;\npub const main = fn(): i32 { return package.hidden; };\n");

    const auto ran{ghoti(dir, "run", "geo/one.gh")};
    INFO(ran.said);
    CHECK(ran.code == 7);
    const auto hidden{ghoti(dir, "analyze", "geo/two.gh")};
    CHECK(hidden.code != 0);
    CHECK(hidden.said.contains("hidden"));
}

TEST_CASE("In a dependency's files `import package;` is the dependency") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_dependency"};
    dir.write("tide/ghoti.gh",
              manifest_of("tide",
                          artifacts_of(LIB) + "\n    .features = &.{ .{ .name = \"deep\" } },\n"
                                              "    .default_features = &.{\"deep\"},\n"
                                              "    .script = .some(.{ .root = \"build.gh\" }),"));
    dir.write(
        "tide/lib.gh",
        "pub import in;\nimport made;\npub const which = 20;\npub const extra = made.extra;\n");
    dir.write("tide/in/mod.gh", "import package;\npub const it = package.which;\n");
    // What a dependency's script writes is kept with the project being built, and is still its own
    dir.write("tide/build.gh", R"(
import script;

pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("made.gh", "import package;\npub const extra = package.which + (if (@cfgValue(feature.deep)) 1 else 0);\n");
    script.emit(.{ .generated = &.{"made.gh"} });
};
)");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          artifacts_of(APP) + "\n    .dependencies = &.{ .{ .name = \"tide\", "
                                              ".path = .some(\"../tide\") } },"));
    dir.write("app/main.gh",
              "import tide;\npub const which = 5;\nimport in;\n"
              "pub const main = fn(): i32 { return tide.in.it + tide.extra + in.it; };\n");
    dir.write("app/in/mod.gh", "import package;\npub const it = package.which;\n");

    std::ostringstream said;
    const auto         ran{cmd::package_cmd{
        {.what = cmd::packages::action::RUN, .from = (dir.path / "app").string()}, said}
                               .execute()};
    INFO(said.str());
    REQUIRE_FALSE(ran);
    CHECK(static_cast<u64>(ran.error()) == 46);
}

TEST_CASE("In a library with no manifest `import package;` is the library's root") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_library"};
    dir.write("tools/root.gh", "pub import in;\npub const which = 6;\n");
    dir.write("tools/in/mod.gh", "import package;\npub const it = package.which;\n");
    dir.write("main.gh", "import tools;\npub const main = fn(): i32 { return tools.in.it; };\n");
    const auto ran{
        ghoti(dir,
              "run",
              "main.gh",
              {"-m", fmt::format("tools,{}", (dir.path / "tools" / "root.gh").string())})};
    INFO(ran.said);
    CHECK(ran.code == 6);

    dir.write("one.gh", "import package;\npub const main = fn(): i32 { return 0; };\n");
    const auto loose{ghoti(dir, "analyze", "one.gh")};
    CHECK(loose.code != 0);
    CHECK(loose.said.contains("ghoti.gh"));
}

TEST_CASE("Nothing else can be named what a file imports its own package as") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_name"};
    dir.write("tide/ghoti.gh", manifest_of("tide", artifacts_of(LIB)));
    dir.write("tide/lib.gh", "pub const a = 1;\n");
    dir.write("app/ghoti.gh", manifest_of("app", artifacts_of(APP)));
    dir.write("app/main.gh", "pub const which = 4;\npub const main = fn(): i32 { return 0; };\n");
    dir.write("app/package/mod.gh", "pub const which = 8;\n");
    dir.write("app/one.gh",
              "import package;\npub const main = fn(): i32 { return package.which; };\n");

    // The package wins over the folder beside the file, with a warning
    const auto ran{ghoti(dir, "run", "app/one.gh")};
    INFO(ran.said);
    CHECK(ran.code == 4);
    CHECK(ran.said.contains("not the folder beside this file"));

    const auto library{
        ghoti(dir,
              "analyze",
              "app/one.gh",
              {"-m", fmt::format("package,{}", (dir.path / "tide" / "lib.gh").string())})};
    CHECK(library.code != 0);
    CHECK(library.said.contains("no library can be named 'package'"));

    std::ostringstream said;
    CHECK_FALSE(cmd::add_cmd{{.path = (dir.path / "tide").string(),
                              .name = "package",
                              .from = (dir.path / "app").string()},
                             said}
                    .execute());
    CHECK(said.str().contains("can't be named 'package'"));

    dir.write("app/ghoti.gh",
              manifest_of("app",
                          artifacts_of(APP) + "\n    .dependencies = &.{ .{ .name = \"package\", "
                                              ".path = .some(\"../tide\") } },"));
    const auto declared{ghoti(dir, "analyze", "app/one.gh")};
    CHECK(declared.code != 0);
    CHECK(declared.said.contains("can't be named 'package'"));
}

TEST_CASE("A build script can't import the package it runs before, and reads its features") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_script"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          artifacts_of(APP) +
                              "\n    .features = &.{ .{ .name = \"on\" }, .{ .name "
                              "= \"off\" } },\n    .default_features = &.{\"on\"},\n"
                              "    .script = .some(.{ .root = \"build.gh\" }),"));
    dir.write("main.gh", "import made;\npub const main = fn(): i32 { return made.n; };\n");
    constexpr std::string_view SCRIPT{R"(
import script;
{}
pub const main = fn(args: [][:0]u8): void {{
    let run = script.Run.from(args);
    let on = (if (@cfgValue(feature.on)) 1 else 0) + (if (@cfgValue(feature.off)) 2 else 0);
    _ = run.write("made.gh", if (on == 1) "pub const n = 3;\n" else "pub const n = 4;\n");
    script.emit(.{{ .generated = &.{{"made.gh"}} }});
}};
)"};
    dir.write("build.gh", fmt::format(SCRIPT, ""));
    const auto ran{ghoti(dir, "run", "main.gh")};
    INFO(ran.said);
    CHECK(ran.code == 3);

    dir.write("build.gh", fmt::format(SCRIPT, "import package;"));
    const auto early{ghoti(dir, "run", "main.gh")};
    CHECK(early.code != 3);
    CHECK(early.said.contains("before its package is built"));

    dir.write("build.gh", fmt::format(SCRIPT, "const missing = @cfgValue(feature.missing);"));
    const auto undeclared{ghoti(dir, "run", "main.gh")};
    CHECK(undeclared.code != 3);
    CHECK(undeclared.said.contains("declares no feature 'missing'"));

    dir.write("build.gh", R"(
import script;
pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("package.gh", "");
    script.emit(.{ .generated = &.{"package.gh"} });
};
)");
    const auto named{ghoti(dir, "run", "main.gh")};
    CHECK(named.code != 3);
    CHECK(named.said.contains("can't be named 'package'"));
}

TEST_CASE("A script outside of its package reads the package's features too") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"import_package_shared_script"};
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          artifacts_of(APP) +
                              "\n    .features = &.{ .{ .name = \"on\" } },\n"
                              "    .default_features = &.{\"on\"},\n"
                              "    .script = .some(.{ .root = \"../shared/build.gh\" "
                              "}),"));
    dir.write("app/main.gh", "import made;\npub const main = fn(): i32 { return made.n; };\n");
    dir.write("shared/build.gh", R"(
import script;
pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("made.gh", if (@cfgValue(feature.on)) "pub const n = 3;\n" else "pub const n = 4;\n");
    script.emit(.{ .generated = &.{"made.gh"} });
};
)");
    const auto ran{ghoti(dir, "run", "app/main.gh")};
    INFO(ran.said);
    CHECK(ran.code == 3);
}

} // namespace ghoti::tests
