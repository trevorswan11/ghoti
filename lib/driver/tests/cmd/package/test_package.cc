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
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "codegen/target.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/package.hh"
#include "driver/package/manifest.hh"
#include "ghoti/config.h"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view MANIFEST{R"(import build;

pub const package: build.Package = .{
    .name = "tidepool",
    .version = "0.3.1",
    .ghoti = ">=0.4.0",
    .artifacts = &.{
        .{ .name = "tidepool", .kind = .static_lib, .root = "src/lib.gh", .emit_h = true },
        .{ .name = "tide", .kind = .exe, .root = "src/main.gh", .emit = &.{.llvm_ir} },
        .{ .name = "checks", .kind = .tests, .root = "src/checks.gh" },
    },
    .profiles = &.{
        .{ .name = "release", .strip = .some(true) },
    },
};
)"};

constexpr std::string_view LIBRARY{R"(
pub const high_water = fn(day: i32): i32 {
    return day * 2 + 1;
};

export const tide_high_water = fn(day: i32): i32 {
    return high_water(day);
};

test "high water rises by the day" {
    @assert(high_water(3) == 7);
}
)"};

constexpr std::string_view PROGRAM{R"(
import "lib.gh" as lib;

pub const main = fn(): i32 {
    return lib.high_water(3);
};
)"};

constexpr std::string_view CHECKS{R"(
import "lib.gh" as lib;

test "the first day" {
    @assert(lib.high_water(0) == 1);
}
)"};

// A package folder with a library, a program and a test file
struct package_fixture {
    tempdir dir{"package_cmd"};

    package_fixture() {
        dir.write("ghoti.gh", MANIFEST);
        dir.write("src/lib.gh", LIBRARY);
        dir.write("src/main.gh", PROGRAM);
        dir.write("src/checks.gh", CHECKS);
    }

    [[nodiscard]] auto options(cmd::packages::action what) const -> cmd::packages::options {
        return {.what = what, .from = (dir.path / "src").string()};
    }

    [[nodiscard]] auto built(std::string_view profile, std::string_view name) const
        -> std::filesystem::path {
        return dir.path / "ghoti-out" / profile / name;
    }
};

[[nodiscard]] auto exe_name(std::string_view name) -> std::string {
    return std::string{name} +
           std::string{codegen::get_default_output_extension(codegen::output_type::EXECUTABLE)};
}

} // namespace

TEST_CASE("ghoti build builds every artifact of the package it is run in") {
    const codegen::llvm_scope scope;
    const package_fixture     package;

    std::ostringstream said;
    cmd::package_cmd   build{package.options(cmd::packages::action::BUILD), said};
    INFO(said.str());
    REQUIRE(build.execute());

    const auto exe{package.built("debug", exe_name("tide"))};
    REQUIRE(path_utils::is_file(exe));
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 7);
    CHECK(path_utils::read_file(package.built("debug", "tidepool.h")).contains("high_water"));
    // A tests artifact is `ghoti test`'s to build
    CHECK_FALSE(path_utils::is_file(package.built("debug", exe_name("checks"))));
}

TEST_CASE("ghoti build takes one artifact, a profile and somewhere else to write") {
    const codegen::llvm_scope scope;
    const package_fixture     package;

    auto opts{package.options(cmd::packages::action::BUILD)};
    opts.artifact = "tide";
    opts.profile  = "release";
    std::ostringstream said;
    REQUIRE(cmd::package_cmd{opts, said}.execute());
    const auto release{package.built("release", exe_name("tide"))};
    REQUIRE(path_utils::is_file(release));
    CHECK_FALSE(path_utils::is_file(package.built("release", "tidepool.h")));

    opts.profile = "debug";
    opts.out_dir = (package.dir.path / "elsewhere").string();
    REQUIRE(cmd::package_cmd{opts, said}.execute());
    const auto debug{package.dir.path / "elsewhere" / exe_name("tide")};
    REQUIRE(path_utils::is_file(debug));
    // The release profile strips, where debug keeps its symbols
    CHECK(std::filesystem::file_size(release) <= std::filesystem::file_size(debug));
}

TEST_CASE("ghoti build writes the forms of code an artifact or the command line asks for") {
    const codegen::llvm_scope scope;
    const package_fixture     package;

    auto opts{package.options(cmd::packages::action::BUILD)};
    opts.artifact = "tide";
    std::ostringstream said;
    REQUIRE(cmd::package_cmd{opts, said}.execute());
    CHECK(path_utils::read_file(package.built("debug", "tide.ll")).contains("define"));
    CHECK_FALSE(path_utils::is_file(package.built("debug", "tide.s")));

    // The command line's forms are written for every artifact built, beside its own
    using package::emit_kind;
    opts.artifact.clear();
    opts.out_dir = (package.dir.path / "forms").string();
    opts.emit    = {emit_kind::ASM, emit_kind::GIR, emit_kind::UIR, emit_kind::LLVM_BC};
    REQUIRE(cmd::package_cmd{opts, said}.execute());
    const auto forms{package.dir.path / "forms"};
    for (const auto* name : {"tide.ll",
                             "tide.s",
                             "tide.gir",
                             "tide.uir",
                             "tide.bc",
                             "tidepool.s",
                             "tidepool.gir",
                             "tidepool.uir",
                             "tidepool.bc"}) {
        INFO(name);
        CHECK(path_utils::is_file(forms / name));
    }
    CHECK(path_utils::read_file(forms / "tidepool.gir").contains("high_water"));
    CHECK_FALSE(path_utils::is_file(forms / "tidepool.ll"));
}

TEST_CASE("ghoti build says what it can't find") {
    const package_fixture package;
    const auto            refused{[&](cmd::packages::options opts) {
        std::ostringstream said;
        const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
        REQUIRE_FALSE(result);
        return said.str();
    }};

    auto unknown{package.options(cmd::packages::action::BUILD)};
    unknown.artifact = "tied";
    CHECK(refused(unknown).contains("has no artifact named 'tied'; it has tidepool, tide, checks"));

    auto tests{package.options(cmd::packages::action::BUILD)};
    tests.artifact = "checks";
    CHECK(refused(tests).contains("'ghoti test checks' runs"));

    auto profile{package.options(cmd::packages::action::BUILD)};
    profile.profile = "fastest";
    CHECK(refused(profile).contains("has no profile named 'fastest'; it has debug, release"));

    const tempdir empty{"package_none"};
    CHECK(refused({.from = empty.path.string()}).contains("No 'ghoti.gh' here or in a folder"));
}

TEST_CASE("Artifacts that share a name are built one per target") {
    const codegen::llvm_scope scope;
    tempdir                   dir{"package_per_target"};
    dir.write("src/win.gh", "pub const main = fn(): i32 { return 2; };\n");
    dir.write("src/posix.gh", "pub const main = fn(): i32 { return 1; };\n");
    const auto manifest{[&](std::string_view win_when, std::string_view posix_when) {
        dir.write("ghoti.gh",
                  fmt::format("import build;\n\npub const package: build.Package = .{{\n"
                              "    .name = \"tide\",\n    .version = \"0.1.0\",\n"
                              "    .ghoti = \">=0.4.0\",\n    .artifacts = &.{{\n"
                              "        .{{ .name = \"tide\", .kind = .exe, .root = "
                              "\"src/win.gh\", .when = {} }},\n"
                              "        .{{ .name = \"tide\", .kind = .exe, .root = "
                              "\"src/posix.gh\", .when = {} }},\n    }},\n}};\n",
                              win_when,
                              posix_when));
    }};
    const auto run{[&](std::string artifact) {
        cmd::packages::options opts{.what = cmd::packages::action::RUN, .from = dir.path.string()};
        opts.artifact = std::move(artifact);
        std::ostringstream said;
        const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
        return std::pair{result ? 0 : static_cast<u64>(result.error()), said.str()};
    }};

    manifest(".{ .os = .windows }", ".{ .none_of = &.{ .{ .os = .windows } } }");
    const u64 expected{GHOTI_WINDOWS ? 2U : 1U};
    CHECK(run("").first == expected);
    CHECK(run("tide").first == expected);

    // Both hold on every target but UEFI, so the host has two
    manifest(".{ .none_of = &.{ .{ .os = .uefi } } }", ".{ .none_of = &.{ .{ .os = .uefi } } }");
    CHECK(run("").second.contains("more than one artifact named 'tide' for this target"));
}

TEST_CASE("ghoti run and ghoti test with no file are the package's") {
    const codegen::llvm_scope scope;
    const package_fixture     package;

    std::ostringstream said;
    const auto ran{cmd::package_cmd{package.options(cmd::packages::action::RUN), said}.execute()};
    // The program's exit status is the command's
    REQUIRE_FALSE(ran);
    CHECK(static_cast<u64>(ran.error()) == 7);

    cmd::package_cmd test{package.options(cmd::packages::action::TEST), said};
    INFO(said.str());
    CHECK(test.execute());
}

TEST_CASE("ghoti run gives compile-time code the manifest's seed, unless the flag gives one") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"package_seed"};
    dir.write("ghoti.gh", R"(import build;

pub const package: build.Package = .{
    .name = "seeded",
    .version = "0.1.0",
    .ghoti = ">=0.4.0",
    .artifacts = &.{ .{ .name = "seeded", .kind = .exe, .root = "src/main.gh" } },
    .comptime_seed = .some(21),
};
)");
    dir.write("src/main.gh",
              "pub const main = fn(): i32 { return @intCast(@comptimeSeed() & 0x7f); };\n");

    std::ostringstream     said;
    cmd::packages::options opts{.what = cmd::packages::action::RUN, .from = dir.path.string()};
    const auto             from_manifest{cmd::package_cmd{opts, said}.execute()};
    INFO(said.str());
    REQUIRE_FALSE(from_manifest);
    CHECK(static_cast<u64>(from_manifest.error()) == 21);

    opts.shared.comptime_seed = "5";
    const auto from_flag{cmd::package_cmd{opts, said}.execute()};
    REQUIRE_FALSE(from_flag);
    CHECK(static_cast<u64>(from_flag.error()) == 5);
}

TEST_CASE("build, and run and test with no file, parse to the package command") {
    const auto parsed{[](std::vector<std::string> argv) {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        auto            cmd{UNWRAP(parser.parse())};
        return UNWRAP(cmd->as_opt<cmd::package_cmd>()).get_opts();
    }};

    const auto build{parsed({"ghoti", "build", "tide", "--profile", "release", "-o", "out"})};
    CHECK(build.what == cmd::packages::action::BUILD);
    CHECK(build.artifact == "tide");
    CHECK(build.profile == "release");
    CHECK(build.out_dir == "out");
    CHECK(build.emit.empty());
    using package::emit_kind;
    CHECK(parsed({"ghoti", "build", "--emit-llvm-ir", "--emit-asm", "--emit-h"}).emit ==
          std::vector<emit_kind>{emit_kind::LLVM_IR, emit_kind::ASM, emit_kind::H});

    const auto run{parsed({"ghoti", "run", "--bin", "tide", "first", "second"})};
    CHECK(run.what == cmd::packages::action::RUN);
    CHECK(run.artifact == "tide");
    CHECK(run.program_args == std::vector<std::string>{"first", "second"});

    CHECK(parsed({"ghoti", "run"}).what == cmd::packages::action::RUN);
    const auto test{parsed({"ghoti", "test", "--profile", "release"})};
    CHECK(test.what == cmd::packages::action::TEST);
    CHECK(test.profile == "release");
}

} // namespace ghoti::tests
