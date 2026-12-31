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
#include "codegen/target.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/package.hh"
#include "driver/cmd/package_settings.hh"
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

TEST_CASE("What the command line says of C wins over a manifest, for one file and a package") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_c_flags"};
    dir.write(
        "ghoti.gh",
        manifest_of("app",
                    "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = \"main\", "
                    ".c = .{ .include_dirs = &.{\".\"}, .sources = &.{\"level.c\"}, .flags = "
                    "&.{\"-DLEVEL=3\"} }, .link = .{ .c_runtime = .none } } },"));
    dir.write("level.h", "int level(void);\n");
    dir.write("level.c", "int level(void) { return LEVEL; }\n");
    // A root needs no extension to be the package's
    dir.write("main",
              "import c \"level.h\" as h;\n"
              "pub const main = fn(): i32 { return @intCast(h.level()); };\n");

    const auto [flag, wanted]{GENERATE(table<std::string, u64>({
        {"", 3},
        {"-DLEVEL=5", 5},
        {"--c-flag=-DLEVEL=6", 6},
    }))};
    CAPTURE(flag);
    std::vector<std::string> flags{"--no-system-includes"};
    if (!flag.empty()) { flags.emplace_back(flag); }
    const auto ran{ghoti(dir, "run", "main", flags)};
    INFO(ran.said);
    CHECK(ran.code == wanted);

    cmd::packages::options opts{.what = cmd::packages::action::RUN, .from = dir.path.string()};
    opts.shared.c_headers.no_system_includes = true;
    if (flag.starts_with("-D")) { opts.shared.c_headers.defines = {"LEVEL=5"}; }
    if (flag.starts_with("--")) { opts.shared.c_headers.flags = {"-DLEVEL=6"}; }
    std::ostringstream said;
    const auto         built{cmd::package_cmd{std::move(opts), said}.execute()};
    INFO(said.str());
    REQUIRE_FALSE(built);
    CHECK(static_cast<u64>(built.error()) == wanted);
}

TEST_CASE("One file is analyzed and built to an object past the libraries its package links") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_libraries"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = "
                          "\"main.gh\", .link = .{ .inputs = &.{\"libfoo.a\"} } } },"));
    dir.write("libfoo.a", "!<arch>\n");
    dir.write("main.gh", "pub const main = fn(): i32 { return 0; };\n");
    const auto analyzed{ghoti(dir, "analyze", "main.gh")};
    INFO(analyzed.said);
    CHECK(analyzed.code == 0);
    const auto output{(dir.path / "out" / "main.o").string()};
    const auto built{ghoti(dir, "build-obj", "main.gh", {"-o", output})};
    INFO(built.said);
    CHECK(built.code == 0);
    // One the command line gives is still refused
    const auto given{ghoti(
        dir, "build-obj", "main.gh", {"-o", output, "--object", (dir.path / "libfoo.a").string()})};
    CHECK(given.said.contains("an object file can't hold the library"));
}

TEST_CASE("--c-runtime detect is kept over the one a manifest names") {
    const tempdir dir{"file_c_runtime"};
    dir.write("ghoti.gh",
              manifest_of("app",
                          "    .artifacts = &.{ .{ .name = \"app\", .kind = .exe, .root = "
                          "\"main.gh\", .link = .{ .c_runtime = .none } } },"));
    dir.write("main.gh", "pub const main = fn(): i32 { return 0; };\n");
    const auto runtime_of{[&](std::string given) {
        cmd::build::raw_options raw{};
        raw.input     = (dir.path / "main.gh").string();
        raw.c_runtime = std::move(given);
        std::ostringstream said;
        return UNWRAP(cmd::packages::in_package(
                          std::move(raw), codegen::output_type::EXECUTABLE, said))
            .c_runtime;
    }};
    CHECK(runtime_of("") == "none");
    CHECK(runtime_of("detect") == "detect");
    CHECK(runtime_of("libc") == "libc");
}

TEST_CASE("What a package links tells one file whether it has the C library, by flag or manifest") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_link_libc"};
    dir.write("libc.so", "");
    dir.write("main.gh",
              "@cfg (!link_libc) { @compileError(\"no C library\"); }\n"
              "pub const main = fn(): i32 { return 0; };\n");
    const auto has_libc{[&](std::string_view link, std::vector<std::string> flags) {
        dir.write(
            "ghoti.gh",
            manifest_of("app",
                        fmt::format("    .artifacts = &.{{ .{{ .name = \"app\", .kind = .exe, "
                                    ".root = \"main.gh\", .link = .{{ {} }} }} }},",
                                    link)));
        flags.insert(flags.end(), {"--target", "x86_64-unknown-linux-gnu"});
        const auto ran{ghoti(dir, "analyze", "main.gh", std::move(flags))};
        INFO(ran.said);
        CHECK((ran.code == 0 || ran.said.contains("no C library")));
        return ran.code == 0;
    }};
    CHECK_FALSE(has_libc("", {}));
    // A library that an object can't hold is linked later all the same
    CHECK(has_libc(".inputs = &.{\"libc.so\"}", {}));
    CHECK_FALSE(has_libc(".inputs = &.{\"libc.so\"}, .c_runtime = .none", {}));
    CHECK(has_libc(".inputs = &.{\"libc.so\"}, .c_runtime = .none", {"--c-runtime", "detect"}));
    CHECK(has_libc(".c_runtime = .none", {"--c-runtime", "libc"}));
}

namespace {

// A package whose script leaves a file beside its manifest, so whether it ran can be told
auto write_scripted(const tempdir& dir) -> void {
    dir.write(
        "ghoti.gh",
        manifest_of("app",
                    fmt::format("{}\n    .script = .some(.{{ .root = \"build.gh\" }}),", PROGRAM)));
    dir.write("main.gh", "import tables;\npub const main = fn(): i32 { return tables.answer; };\n");
    dir.write("plain.gh", "pub const main = fn(): i32 { return 5; };\n");
    dir.write("build.gh", R"(
import script;

pub const main = fn(args: [][:0]u8): void {
    let run = script.Run.from(args);
    _ = run.write("tables.gh", "pub const answer = 42;\n");
    script.emit(.{ .generated = &.{"tables.gh"} });
};
)");
}
[[nodiscard]] auto ran_script(const tempdir& dir) -> bool {
    return std::filesystem::exists(dir.path / ".ghoti-cache" / "script");
}

} // namespace

TEST_CASE("Analyzing a file runs no build script unless it is asked to") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_analyze_script"};
    write_scripted(dir);

    const auto needs{ghoti(dir, "analyze", "main.gh")};
    CHECK(needs.code != 0);
    CHECK(needs.said.contains("The build script of package 'app' has not run"));
    CHECK(needs.said.contains("--run-scripts"));
    CHECK(needs.said.contains("tables"));
    // One that needs nothing of it is fine, and told all the same
    const auto plain{ghoti(dir, "analyze", "plain.gh")};
    CHECK(plain.code == 0);
    CHECK(plain.said.contains("has not run"));
    CHECK_FALSE(ran_script(dir));

    const auto asked{ghoti(dir, "analyze", "main.gh", {"--run-scripts"})};
    INFO(asked.said);
    CHECK(asked.code == 0);
    CHECK(ran_script(dir));
    // What it answered is read from then on, until something it reads changes
    const auto kept{ghoti(dir, "analyze", "main.gh")};
    CHECK(kept.code == 0);
    CHECK_FALSE(kept.said.contains("has not run"));
    dir.write("build.gh", "import script;\npub const main = fn(_: [][:0]u8): void {};\n");
    CHECK(ghoti(dir, "analyze", "plain.gh").said.contains("has not run"));
}

TEST_CASE("No build script runs for a request that is refused for what it asks") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_refused_script"};
    write_scripted(dir);

    const std::string command{GENERATE("run", "test", "build-exe", "analyze")};
    const auto        flags{GENERATE(as<std::vector<std::string>>{},
                                     std::vector<std::string>{"--comptime-seed", "nope"},
                                     std::vector<std::string>{"-M", "fastest"},
                                     std::vector<std::string>{"-m", "lib"},
                                     std::vector<std::string>{"-m", "lib,gone.gh"},
                                     std::vector<std::string>{"--object", "gone.o"},
                                     std::vector<std::string>{"--assembly", "gone.s"},
                                     std::vector<std::string>{"--llvm-ir", "gone.ll"},
                                     std::vector<std::string>{"--debug-info", "--no-debug-info"})};
    CAPTURE(command, flags);
    auto given{flags};
    if (command == "analyze") { given.emplace_back("--run-scripts"); }
    CHECK(ghoti(dir, command, "main.gh", given).code != 0);
    CHECK_FALSE(ran_script(dir));
}

TEST_CASE("An object that isn't there is found missing before a build script runs") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"file_missing_input"};
    write_scripted(dir);
    const auto built{ghoti(dir, "build-exe", "main.gh", {(dir.path / "gone.o").string()})};
    CHECK(built.code != 0);
    CHECK(built.said.contains("gone.o"));
    CHECK_FALSE(ran_script(dir));
}

TEST_CASE("A package's request is checked with no artifact it isn't for") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"package_checked_request"};
    dir.write(
        "ghoti.gh",
        manifest_of("app",
                    "    .artifacts = &.{\n"
                    "        .{ .name = \"native\", .kind = .object, .root = \"native.c\" },\n"
                    "        .{ .name = \"checks\", .kind = .tests, .root = \"checks.gh\" },"
                    "\n    },"));
    dir.write("native.c", "int native(void) { return 1; }\n");
    dir.write("checks.gh", "test \"one\" { @assert(1 + 1 == 2); }\n");
    cmd::packages::options opts{.what = cmd::packages::action::TEST, .from = dir.path.string()};
    opts.shared.emit_uir_path.emplace((dir.path / "checks.uir").string());
    std::ostringstream said;
    const auto         tested{cmd::package_cmd{std::move(opts), said}.execute()};
    INFO(said.str());
    CHECK(tested);
    CHECK(path_utils::is_file(dir.path / "checks.uir"));
}

TEST_CASE("Nor does one run for a package build that can't be carried out") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"package_refused_script"};
    write_scripted(dir);
    const auto refused{[&](cmd::packages::options opts) {
        opts.what = cmd::packages::action::BUILD;
        opts.from = dir.path.string();
        std::ostringstream said;
        CHECK_FALSE(cmd::package_cmd{std::move(opts), said}.execute());
        CHECK_FALSE(ran_script(dir));
        return said.str();
    }};
    CHECK(refused({.artifact = "gone"}).contains("has no artifact named 'gone'; it has app"));
    CHECK(refused({.profile = "gone"}).contains("no profile named 'gone'"));
    cmd::packages::options unseeded{};
    unseeded.shared.comptime_seed = "nope";
    CHECK(refused(std::move(unseeded)).contains("nope"));
}

} // namespace ghoti::tests
