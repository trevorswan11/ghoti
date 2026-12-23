#include <filesystem>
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
#include "driver/cmd/package.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "ghoti/config.h"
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

constexpr std::string_view LIBRARY{
    R"(    .artifacts = &.{ .{ .name = "lib", .kind = .static_lib, .root = "lib.gh" } },)"};
constexpr std::string_view PROGRAM{
    R"(    .artifacts = &.{ .{ .name = "app", .kind = .exe, .root = "main.gh" } },)"};

// The exit status of the program the package in `dir`/app builds, with `features` asked for
[[nodiscard]] auto ran(const tempdir& dir, std::vector<std::string> features = {}) -> u64 {
    cmd::packages::options opts{.what = cmd::packages::action::RUN,
                                .from = (dir.path / "app").string()};
    opts.shared.enabled_features             = std::move(features);
    opts.shared.c_headers.no_system_includes = true;
    std::ostringstream said;
    const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
    INFO(said.str());
    return result ? 0 : static_cast<u64>(result.error());
}

// What building the package in `dir`/app reports, which must be a failure
[[nodiscard]] auto refused(const tempdir& dir) -> std::string {
    std::ostringstream said;
    cmd::package_cmd   build{{.from = (dir.path / "app").string()}, said};
    REQUIRE_FALSE(build.execute());
    return said.str();
}

// The packages `dir`/app reaches when built for `triple`, by name
[[nodiscard]] auto reached(const tempdir& dir, std::string_view triple)
    -> std::vector<std::string> {
    std::ostringstream said;
    const auto         root{UNWRAP(package::load(dir.path / "app" / "ghoti.gh", said))};
    const auto         packages{
        package::resolve(root, {.target = target::target_facts::resolve(triple)}, said)};
    INFO(said.str());
    std::vector<std::string> names;
    for (const auto& each : UNWRAP(packages).packages) { names.emplace_back(each.declared.name); }
    return names;
}

} // namespace

TEST_CASE("A package imports a path dependency's library by the name it gives it") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"deps_path"};
    dir.write("common/ghoti.gh", manifest_of("common-utils", LIBRARY));
    dir.write("common/lib.gh", "pub const answer = fn(): i32 { return 42; };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} + "\n    .dependencies = &.{ .{ .name = "
                                                 "\"common\", .path = .some(\"../common\") } },"));
    dir.write("app/main.gh",
              "import common;\npub const main = fn(): i32 { return common.answer(); };\n");
    CHECK(ran(dir) == 42);
}

TEST_CASE("Two packages can mean different packages by the same name") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"deps_names"};
    dir.write("one/ghoti.gh", manifest_of("one", LIBRARY));
    dir.write("one/lib.gh", "pub const id = fn(): i32 { return 1; };\n");
    dir.write("two/ghoti.gh", manifest_of("two", LIBRARY));
    dir.write("two/lib.gh", "pub const id = fn(): i32 { return 2; };\n");
    dir.write("common/ghoti.gh",
              manifest_of("common",
                          std::string{LIBRARY} + "\n    .dependencies = &.{ .{ .name = "
                                                 "\"util\", .path = .some(\"../two\") } },"));
    dir.write("common/lib.gh",
              "import util;\npub const util_id = fn(): i32 { return util.id(); };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} +
                              "\n    .dependencies = &.{\n"
                              "        .{ .name = \"util\", .path = .some(\"../one\") },\n"
                              "        .{ .name = \"common\", .path = .some(\"../common\") },\n"
                              "    },"));
    dir.write("app/main.gh",
              "import util;\nimport common;\n"
              "pub const main = fn(): i32 { return util.id() + common.util_id() * 10; };\n");
    CHECK(ran(dir) == 21);
}

TEST_CASE("Features are each package's own, and reach a dependency when asked to") {
    const codegen::llvm_scope scope;
    tempdir                   dir{"deps_features"};
    dir.write("common/ghoti.gh",
              manifest_of("common",
                          std::string{LIBRARY} +
                              "\n    .features = &.{ .{ .name = \"fast\" }, .{ .name = \"safe\" } "
                              "},\n    .default_features = &.{\"safe\"},"));
    dir.write("common/lib.gh",
              "pub const level = fn(): i32 {\n"
              "    return (if (@cfgValue(feature.fast)) 1 else 0) + "
              "(if (@cfgValue(feature.safe)) 2 else 0);\n};\n");
    const auto app{[&](std::string_view dependency) {
        dir.write("app/ghoti.gh",
                  manifest_of("app",
                              fmt::format("{}\n    .dependencies = &.{{ {} }},\n"
                                          "    .features = &.{{ .{{ .name = \"turbo\", .enables "
                                          "= &.{{\"common/fast\"}} }} }},",
                                          PROGRAM,
                                          dependency)));
    }};
    dir.write("app/main.gh",
              "import common;\npub const main = fn(): i32 {\n"
              "    return common.level() + (if (@cfgValue(feature.turbo)) 4 else 0);\n};\n");

    app(R"(.{ .name = "common", .path = .some("../common") })");
    CHECK(ran(dir) == 2);
    // A feature of this package turns one of the dependency's on
    CHECK(ran(dir, {"turbo"}) == 7);

    app(".{ .name = \"common\", .path = .some(\"../common\"), .features = &.{\"fast\"}, "
        ".default_features = false }");
    CHECK(ran(dir) == 1);

    // `fast` is the dependency's feature, not this package's
    dir.write("app/main.gh",
              "pub const main = fn(): i32 { return if (@cfgValue(feature.fast)) 1 else 0; };\n");
    CHECK(refused(dir).contains("the package declares no feature 'fast'"));
}

TEST_CASE("An optional dependency is part of the build once a feature names it") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"deps_optional"};
    dir.write("zlib/ghoti.gh", manifest_of("zlib", LIBRARY));
    dir.write("zlib/lib.gh", "pub const ratio = fn(): i32 { return 9; };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} +
                              "\n    .dependencies = &.{ .{ .name = \"zlib\", .path = "
                              ".some(\"../zlib\"), .optional = true } },\n    .features = &.{ .{ "
                              ".name = \"compress\", .enables = &.{\"dep:zlib\"} } },"));
    dir.write("app/main.gh",
              "@cfg (feature.compress) {\n    import zlib;\n"
              "    const ratio = fn(): i32 { return zlib.ratio(); };\n} else {\n"
              "    const ratio = fn(): i32 { return 1; };\n}\n"
              "pub const main = fn(): i32 { return ratio(); };\n");

    CHECK(ran(dir) == 1);
    CHECK(ran(dir, {"compress"}) == 9);
    CHECK(reached(dir, "x86_64-unknown-linux-gnu") == std::vector<std::string>{"app"});
}

TEST_CASE("A dependency's condition decides the targets it is part of") {
    const tempdir dir{"deps_conditions"};
    dir.write("epoll/ghoti.gh", manifest_of("epoll", LIBRARY));
    dir.write("epoll/lib.gh", "");
    dir.write("kqueue/ghoti.gh", manifest_of("kqueue", LIBRARY));
    dir.write("kqueue/lib.gh", "");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} +
                              "\n    .dependencies = &.{\n"
                              "        .{ .name = \"epoll\", .path = .some(\"../epoll\"), .when = "
                              ".{ .os = .linux } },\n"
                              "        .{ .name = \"kqueue\", .path = .some(\"../kqueue\"), .when "
                              "= .{ .any = &.{ .{ .os = .macos }, .{ .os = .freebsd } } } },\n"
                              "    },"));
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 0; };\n");

    using names = std::vector<std::string>;
    CHECK(reached(dir, "x86_64-unknown-linux-gnu") == names{"app", "epoll"});
    CHECK(reached(dir, "aarch64-apple-darwin") == names{"app", "kqueue"});
    CHECK(reached(dir, "x86_64-pc-windows-msvc") == names{"app"});
}

TEST_CASE("A dependency gives the library it builds for the target") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"deps_per_target"};
    dir.write("common/ghoti.gh",
              manifest_of("common",
                          "    .artifacts = &.{\n"
                          "        .{ .name = \"lib\", .kind = .static_lib, .root = \"win.gh\", "
                          ".when = .{ .os = .windows } },\n"
                          "        .{ .name = \"lib\", .kind = .static_lib, .root = \"posix.gh\", "
                          ".when = .{ .none_of = &.{ .{ .os = .windows } } } },\n"
                          "    },"));
    dir.write("common/win.gh", "pub const answer = fn(): i32 { return 2; };\n");
    dir.write("common/posix.gh", "pub const answer = fn(): i32 { return 1; };\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} + "\n    .dependencies = &.{ .{ .name = "
                                                 "\"common\", .path = .some(\"../common\") } },"));
    dir.write("app/main.gh",
              "import common;\npub const main = fn(): i32 { return common.answer(); };\n");
    CHECK(ran(dir) == (GHOTI_WINDOWS ? 2 : 1));
}

TEST_CASE("What a dependency's library needs to be read and linked comes with it") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"deps_flags"};
    dir.write("common/include/limits_of.h", "#ifdef WIDE\n#define LIMIT 64\n#endif\n");
    dir.write("common/ghoti.gh",
              manifest_of("common",
                          "    .artifacts = &.{ .{ .name = \"lib\", .kind = .static_lib, .root = "
                          "\"lib.gh\", .c = .{ .include_dirs = &.{\"include\"}, .defines = "
                          "&.{\"WIDE\"} } } },"));
    dir.write("common/lib.gh", "import c \"limits_of.h\" as c;\npub const limit = c.LIMIT;\n");
    dir.write("app/ghoti.gh",
              manifest_of("app",
                          std::string{PROGRAM} + "\n    .dependencies = &.{ .{ .name = "
                                                 "\"common\", .path = .some(\"../common\") } },"));
    dir.write("app/main.gh",
              "import common;\npub const main = fn(): i32 { return common.limit; };\n");
    CHECK(ran(dir) == 64);
}

TEST_CASE("A dependency that can't be part of the build says why") {
    tempdir dir{"deps_errors"};
    dir.write("app/main.gh", "pub const main = fn(): i32 { return 0; };\n");
    const auto app{[&](std::string_view fields) {
        dir.write("app/ghoti.gh", manifest_of("app", std::string{PROGRAM} + "\n" + fields.data()));
    }};

    SECTION("Nothing at its path, or no path") {
        app(R"(    .dependencies = &.{ .{ .name = "gone", .path = .some("../gone") } },)");
        CHECK(refused(dir).contains("No package at '../gone': there is no 'ghoti.gh' in it"));
        app("    .dependencies = &.{ .{ .name = \"nowhere\" } },");
        CHECK(refused(dir).contains("Dependency 'nowhere' doesn't say where it is"));
    }

    SECTION("No library to import") {
        dir.write("tool/ghoti.gh", manifest_of("tool", PROGRAM));
        dir.write("tool/main.gh", "pub const main = fn(): i32 { return 0; };\n");
        app(R"(    .dependencies = &.{ .{ .name = "tool", .path = .some("../tool") } },)");
        CHECK(refused(dir).contains("Package 'tool' has no library for 'app' to import as 'tool'"));
    }

    SECTION("A library only for other targets") {
        dir.write("uefi/ghoti.gh",
                  manifest_of("uefi",
                              "    .artifacts = &.{ .{ .name = \"lib\", .kind = .static_lib, "
                              ".root = \"lib.gh\", .when = .{ .os = .uefi } } },"));
        dir.write("uefi/lib.gh", "");
        app(R"(    .dependencies = &.{ .{ .name = "uefi", .path = .some("../uefi") } },)");
        CHECK(refused(dir).contains(
            "Package 'uefi' has no library for 'app' to import as 'uefi' on this target"));
    }

    SECTION("A feature it doesn't have") {
        dir.write("common/ghoti.gh", manifest_of("common", LIBRARY));
        dir.write("common/lib.gh", "");
        app("    .dependencies = &.{ .{ .name = \"common\", .path = .some(\"../common\"), "
            ".features = &.{\"fast\"} } },");
        CHECK(refused(dir).contains("Package 'common' declares no features, so there is no "
                                    "'fast' for package 'app' to turn on"));
    }

    SECTION("A circle") {
        dir.write("common/ghoti.gh",
                  manifest_of("common",
                              std::string{LIBRARY} + "\n    .dependencies = &.{ .{ .name = "
                                                     "\"app\", .path = .some(\"../app\") } },"));
        dir.write("common/lib.gh", "");
        dir.write("app/lib.gh", "");
        dir.write("app/ghoti.gh",
                  manifest_of("app",
                              std::string{LIBRARY} + "\n    .dependencies = &.{ .{ .name = "
                                                     "\"common\", .path = .some(\"../common\") } "
                                                     "},"));
        CHECK(refused(dir).contains(
            "Packages depend on each other in a circle: app -> common -> app"));
    }

    SECTION("A feature that names a dependency the package doesn't have") {
        app(R"(    .features = &.{ .{ .name = "compress", .enables = &.{"dep:zlib"} } },)");
        CHECK(refused(dir).contains("The package has no dependency named 'zlib'"));
    }
}

} // namespace ghoti::tests
