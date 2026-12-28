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
#include "driver/clap/parser.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/package.hh"
#include "driver/package/manifest.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The exit status says which features were on: 1 for `simd`, 2 for `wide`, 4 for `extra`
constexpr std::string_view PROGRAM{R"(
const SIMD: i32 = if (@cfgValue(feature.simd)) 1 else 0;
const WIDE: i32 = if (@cfgValue(feature.wide)) 2 else 0;

@cfg (feature.extra) {
    const EXTRA: i32 = 4;
} else {
    const EXTRA: i32 = 0;
}

pub const main = fn(): i32 {
    return SIMD + WIDE + EXTRA;
};
)"};

constexpr std::string_view MANIFEST{R"(import build;

pub const package: build.Package = .{
    .name = "tide",
    .version = "0.1.0",
    .ghoti = ">=0.4.0",
    .features = &.{
        .{ .name = "simd", .enables = &.{"wide"} },
        .{ .name = "wide" },
        .{ .name = "extra" },
    },
    .default_features = &.{"extra"},
    .artifacts = &.{
        .{ .name = "tide", .kind = .exe, .root = "main.gh" },
        .{ .name = "bench", .kind = .exe, .root = "main.gh", .required_features = &.{"simd"} },
    },
};
)"};

// The exit status of the package's `tide` with `features` asked for on the command line
[[nodiscard]] auto
ran(const tempdir& dir, std::vector<std::string> features, bool no_defaults = false) -> u64 {
    cmd::packages::options opts{.what                = cmd::packages::action::RUN,
                                .artifact            = "tide",
                                .from                = dir.path.string(),
                                .no_default_features = no_defaults};
    opts.shared.enabled_features = std::move(features);
    std::ostringstream said;
    const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
    INFO(said.str());
    return result ? 0 : static_cast<u64>(result.error());
}

} // namespace

TEST_CASE("@cfg(feature.name) reports the features a build turns on") {
    const tempdir dir{"features_file"};
    dir.write("main.gh",
              "comptime {\n    @assert(@cfgValue(feature.simd));\n"
              "    @assert(!@cfgValue(feature.anything_else));\n}\n"
              "pub const main = fn(): void {};\n");

    std::ostringstream off;
    cmd::analyze_cmd   without{{.input_path = dir.path / "main.gh"}, false, off};
    CHECK_FALSE(without.execute());

    std::ostringstream on;
    cmd::analyze_cmd   with{
        {.input_path = dir.path / "main.gh", .enabled_features = {"simd"}}, false, on};
    INFO(on.str());
    CHECK(with.execute());
}

TEST_CASE("A package's features are on by default, by flag, and by what enables them") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"features_package"};
    dir.write("ghoti.gh", MANIFEST);
    dir.write("main.gh", PROGRAM);

    CHECK(ran(dir, {}) == 4);
    CHECK(ran(dir, {"wide"}) == 6);
    // `simd` turns `wide` on with it
    CHECK(ran(dir, {"simd"}) == 7);
    CHECK(ran(dir, {"simd"}, true) == 3);
    CHECK(ran(dir, {}, true) == 0);
}

TEST_CASE("A feature nothing declares is refused, on the command line and in code") {
    tempdir dir{"features_unknown"};
    dir.write("ghoti.gh", MANIFEST);
    dir.write("main.gh", PROGRAM);
    const auto refused{[&](cmd::packages::options opts) {
        opts.from = dir.path.string();
        std::ostringstream said;
        cmd::package_cmd   command{std::move(opts), said};
        REQUIRE_FALSE(command.execute());
        return said.str();
    }};

    cmd::packages::options flagged;
    flagged.shared.enabled_features = {"smid"};
    CHECK(refused(flagged).contains("Package 'tide' has no feature named 'smid', which the "
                                    "command line turns on; it has simd, wide, extra"));

    // An artifact that needs a feature is left out of a build of everything, and says so by name
    cmd::packages::options bench;
    bench.artifact = "bench";
    CHECK(refused(bench).contains("'bench' needs the feature 'simd'"));

    dir.write("main.gh", "const X = @cfgValue(feature.wyde);\npub const main = fn(): void {};\n");
    CHECK(refused({}).contains("the package declares no feature 'wyde'; did you mean 'wide'?"));
}

TEST_CASE("A package's features say nothing about the ones the standard library asks for") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"features_std"};
    dir.write("ghoti.gh", MANIFEST);
    dir.write("main.gh",
              "import std;\n"
              "pub const main = fn(): i32 { return std.math.max(4i32, 3); };\n");
    CHECK(ran(dir, {}) == 4);
}

TEST_CASE("A manifest's features name each other and nothing else") {
    const auto refused{[](std::string_view fields) {
        const tempdir dir{"features_manifest"};
        dir.write("main.gh", "");
        dir.write("ghoti.gh",
                  fmt::format("import build;\n\npub const package: build.Package = .{{\n"
                              "    .name = \"tide\",\n    .version = \"0.1.0\",\n"
                              "    .ghoti = \">=0.4.0\",\n{}\n}};\n",
                              fields));
        std::ostringstream said;
        REQUIRE_FALSE(package::load(dir.path / "ghoti.gh", said));
        return said.str();
    }};

    CHECK(refused("    .features = &.{ .{ .name = \"a\" }, .{ .name = \"a\" } },")
              .contains("The package already has a feature named 'a'"));
    CHECK(refused("    .features = &.{ .{ .name = \"a\", .enables = &.{\"b\"} } },")
              .contains("The package declares no feature named 'b'"));
    CHECK(refused("    .default_features = &.{\"fast\"},")
              .contains("The package declares no feature named 'fast'"));
    CHECK(refused("    .artifacts = &.{ .{ .name = \"t\", .kind = .exe, .root = \"main.gh\", "
                  ".required_features = &.{\"gpu\"} } },")
              .contains("The package declares no feature named 'gpu'"));
}

TEST_CASE("--feature and --no-default-features parse on the commands that analyze") {
    const auto parsed{[](std::vector<std::string> argv) {
        const mock_argv args{std::move(argv)};
        clap::parser    parser{args.argc(), args.argv(), std::cerr, false};
        return UNWRAP(parser.parse());
    }};

    auto        built{parsed(
        {"ghoti", "build", "--feature", "simd", "--feature", "wide", "--no-default-features"})};
    const auto& package{UNWRAP(built->as_opt<cmd::package_cmd>()).get_opts()};
    CHECK(package.shared.enabled_features == std::vector<std::string>{"simd", "wide"});
    CHECK(package.no_default_features);

    auto        analyzed{parsed({"ghoti", "analyze", "--feature", "simd", "main.gh"})};
    const auto& analyze{UNWRAP(analyzed->as_opt<cmd::analyze_cmd>()).get_opts()};
    CHECK(analyze.enabled_features == std::vector<std::string>{"simd"});
}

} // namespace ghoti::tests
