#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "driver/clap/parser.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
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

constexpr std::string_view PROGRAM{
    "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = \"main.gh\" } },"};

} // namespace

TEST_CASE("A command on one file imports what its package depends on") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_dependency"};
    dir.write("tide/ghoti.gh",
              manifest_of("tide",
                          "    .artifacts = &.{ .{ .name = \"tide\", .kind = .static_lib, .root = "
                          "\"lib.gh\", .c = .{ .include_dirs = &.{\"include\"} } } },"));
    dir.write("tide/include/tide.h", "#define TIDE_BASE 40\n");
    dir.write("tide/lib.gh",
              "import c \"tide.h\" as h;\n"
              "pub const high = fn(): i32 { return h.TIDE_BASE + 2; };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          fmt::format("{}\n    .dependencies = &.{{ .{{ .name = \"tide\", .path = "
                                      ".some(\"../tide\") }} }},",
                                      PROGRAM)));
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 1; };\n");
    // Not a root of anything the package builds, and in a folder below its manifest
    dir.write("app/src/deep/one.gh",
              "import tide;\npub const main = fn(): i32 { return tide.high(); };\n"
              "test \"high\" { @assert(tide.high() == 42); }\n");

    const auto ran{ghoti(dir, "run", "app/src/deep/one.gh", {"--no-system-includes"})};
    INFO(ran.said);
    CHECK(ran.code == 42);
    const auto tested{ghoti(dir, "test", "app/src/deep/one.gh", {"--no-system-includes"})};
    INFO(tested.said);
    CHECK(tested.code == 0);
    const auto analyzed{ghoti(dir, "analyze", "app/src/deep/one.gh", {"--no-system-includes"})};
    INFO(analyzed.said);
    CHECK(analyzed.code == 0);
    const auto built{
        ghoti(dir,
              "build-exe",
              "app/src/deep/one.gh",
              {"--no-system-includes", "-o", (dir.path / "out" / "one.exe").string()})};
    INFO(built.said);
    CHECK(built.code == 0);
    CHECK(path_utils::is_file(dir.path / "out" / "one.exe"));

    SECTION("A module the command line names wins over the dependency") {
        dir.write("other.gh", "pub const high = fn(): i32 { return 7; };\n");
        const auto named{ghoti(dir,
                               "run",
                               "app/src/deep/one.gh",
                               {"--no-system-includes",
                                "-m",
                                fmt::format("tide,{}", (dir.path / "other.gh").string())})};
        INFO(named.said);
        CHECK(named.code == 7);
    }
}

TEST_CASE("A command on one file has its package's features and compile-time seed") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_features"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          fmt::format("{}\n    .features = &.{{ .{{ .name = \"on\" }}, .{{ .name = "
                                      "\"off\" }} }},\n    .default_features = &.{{\"on\"}},\n"
                                      "    .comptime_seed = .some(9),",
                                      PROGRAM)));
    dir.write("main.gh", "pub const main = fn(): i32 { return 1; };\n");
    dir.write("one.gh",
              "pub const main = fn(): i32 {\n"
              "    return (if (@cfgValue(feature.on)) 1 else 0)\n"
              "        + (if (@cfgValue(feature.off)) 2 else 0)\n"
              "        + (if (@comptimeSeed() == 9) 4 else 0);\n};\n");

    CHECK(ghoti(dir, "run", "one.gh").code == 5);
    CHECK(ghoti(dir, "run", "one.gh", {"--feature", "off"}).code == 7);
    CHECK(ghoti(dir, "run", "one.gh", {"--no-default-features"}).code == 4);
    // The flag wins over the manifest's seed
    CHECK(ghoti(dir, "run", "one.gh", {"--comptime-seed", "3"}).code == 1);

    // A feature the package doesn't declare is an error in it, as in a package build
    dir.write("two.gh",
              "pub const main = fn(): i32 { return if (@cfgValue(feature.gone)) 1 else 0; };\n");
    CHECK(ghoti(dir, "analyze", "two.gh").code != 0);
    CHECK(ghoti(dir, "analyze", "one.gh", {"--feature", "gone"}).code != 0);
}

TEST_CASE("One file reads C as the artifact it is the root of, else as its package's own") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_c"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{\n"
                          "        .{ .name = \"app\", .kind = .exe, .root = \"main.gh\", .c = .{ "
                          ".include_dirs = &.{\"include\"}, .defines = &.{\"LEVEL=3\"} } },\n"
                          "        .{ .name = \"checks\", .kind = .tests, .root = \"checks.gh\", "
                          ".c = .{ .include_dirs = &.{\"include\"}, .defines = &.{\"LEVEL=8\"} } "
                          "},\n    },"));
    dir.write("include/level.h", "enum { level = LEVEL };\n");
    constexpr std::string_view SOURCE{
        "import c \"level.h\" as h;\n"
        "pub const main = fn(): i32 { return @intCast(h.level); };\n"};
    for (const auto* file : {"main.gh", "checks.gh", "other.gh"}) { dir.write(file, SOURCE); }

    const auto code_of{[&](std::string_view file, std::vector<std::string> flags = {}) {
        flags.emplace_back("--no-system-includes");
        const auto ran{ghoti(dir, "run", file, std::move(flags))};
        UNSCOPED_INFO(ran.said);
        return ran.code;
    }};
    CHECK(code_of("main.gh") == 3);
    CHECK(code_of("checks.gh") == 8);
    // The only program the package builds speaks for a file nothing is built from
    CHECK(code_of("other.gh") == 3);
    CHECK(code_of("other.gh", {"-D", "LEVEL=5"}) == 5);
}

TEST_CASE("One file of a package with several programs and no library gets no C settings") {
    const tempdir dir{"file_programs"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{\n"
                          "        .{ .name = \"a\", .kind = .exe, .root = \"a.gh\", .c = .{ "
                          ".include_dirs = &.{\"include\"} } },\n"
                          "        .{ .name = \"b\", .kind = .exe, .root = \"b.gh\" },\n    },"));
    dir.write("include/level.h", "enum { level = 3 };\n");
    constexpr std::string_view SOURCE{
        "import c \"level.h\" as h;\n"
        "pub const main = fn(): i32 { return @intCast(h.level); };\n"};
    for (const auto* file : {"a.gh", "b.gh", "other.gh"}) { dir.write(file, SOURCE); }

    CHECK(ghoti(dir, "analyze", "a.gh", {"--no-system-includes"}).code == 0);
    CHECK(ghoti(dir, "analyze", "other.gh", {"--no-system-includes"}).code != 0);
}

TEST_CASE("A command on one file runs its package's build script and imports what it wrote") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_script"};
    dir.write(
        "ghoti.gh",
        manifest_of("app",
                    fmt::format("{}\n    .script = .some(.{{ .root = \"build.gh\" }}),", PROGRAM)));
    dir.write("main.gh", "pub const main = fn(): i32 { return 1; };\n");
    dir.write("build.gh", R"(
import script;

pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("tables.gh", "pub const answer = 42;\n");
    script.emit(.{ .generated = &.{"tables.gh"} });
};
)");
    dir.write("one.gh", "import tables;\npub const main = fn(): i32 { return tables.answer; };\n");

    const auto ran{ghoti(dir, "run", "one.gh")};
    INFO(ran.said);
    CHECK(ran.code == 42);
}

TEST_CASE("A broken manifest fails a command on a file under it, and no other") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_broken"};
    dir.write("app/ghoti.gh", manifest_of("app", "    .nothing = 1,"));
    dir.write("app/one.gh", "pub const main = fn(): i32 { return 3; };\n");
    const auto broken{ghoti(dir, "run", "app/one.gh")};
    CHECK(broken.code != 3);
    CHECK(broken.said.contains("nothing"));

    // With no manifest above it a file is only itself, and features are whatever is asked for
    dir.write("loose/one.gh",
              "pub const main = fn(): i32 { return if (@cfgValue(feature.any)) 4 else 3; };\n");
    CHECK(ghoti(dir, "run", "loose/one.gh").code == 3);
    CHECK(ghoti(dir, "run", "loose/one.gh", {"--feature", "any"}).code == 4);

    // A file that isn't there is said to be missing, before anything of the package is read
    const auto missing{ghoti(dir, "run", "app/gone.gh")};
    CHECK(missing.code != 0);
    CHECK_FALSE(missing.said.contains("nothing"));
}

} // namespace ghoti::tests
