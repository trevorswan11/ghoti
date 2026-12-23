#include <filesystem>
#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "codegen/target.hh"
#include "driver/package/manifest.hh"
#include "sema/context.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

// A package folder with `manifest` as its `ghoti.gh` and an empty file at each of `sources`
struct package_dir {
    tempdir dir{"manifest"};

    package_dir(std::string_view manifest, std::initializer_list<std::string_view> sources = {}) {
        dir.write("ghoti.gh", manifest);
        for (const auto source : sources) { dir.write(source, ""); }
    }

    [[nodiscard]] auto path() const -> std::filesystem::path { return dir.path / "ghoti.gh"; }
};

// What loading `manifest` reports, which must be a failure
[[nodiscard]] auto refused(std::string_view                        manifest,
                           std::initializer_list<std::string_view> sources = {}) -> std::string {
    const package_dir  package{manifest, sources};
    std::ostringstream said;
    REQUIRE_FALSE(package::load(package.path(), said));
    return said.str();
}

// A manifest whose package holds `fields` after its name, version and compiler requirement
[[nodiscard]] auto with(std::string_view fields) -> std::string {
    return fmt::format("import build;\n\npub const package: build.Package = .{{\n"
                       "    .name = \"tide\",\n    .version = \"0.3.1\",\n"
                       "    .ghoti = \">=0.4.0\",\n{}\n}};\n",
                       fields);
}

} // namespace

TEST_CASE("A manifest is read into the package it declares") {
    const package_dir  package{with(R"(
    .description = .some("A tide table"),
    .artifacts = &.{
        .{ .name = "tidepool", .kind = .static_lib, .root = "src/lib.gh", .emit_h = true },
        .{
            .name = "tide",
            .kind = .exe,
            .root = "src/main.gh",
            .emit = &.{ .llvm_ir, .assembly, .llvm_ir, .uir },
            .c = .{ .include_dirs = &.{"vendor/include"}, .defines = &.{"WIDE=1"} },
            .link = .{
                .libraries = &.{"m"},
                .search_dirs = &.{"vendor/lib"},
                .c_runtime = .mingw,
                .mingw_dir = .some("vendor/mingw/lib"),
            },
        },
        .{
            .name = "checks",
            .kind = .tests,
            .root = "src/lib.gh",
            .link = .{ .c_runtime = .libc, .libc_dir = .some("vendor/libc") },
        },
    },
    .profiles = &.{
        .{ .name = "release", .strip = .some(true), .lto = .some(true) },
        .{ .name = "small", .inherits = .some("release"), .mode = .some(.release_small) },
        .{ .name = "checked", .mode = .some(.release_safe), .debug_info = .some(true) },
    },)"),
                               {"src/lib.gh", "src/main.gh"}};
    std::ostringstream said;
    const auto         loaded{package::load(package.path(), said)};
    INFO(said.str());
    const auto& manifest{UNWRAP(loaded)};

    CHECK(manifest.name == "tide");
    CHECK(manifest.version == UNWRAP(package::version::parse("0.3.1")));
    CHECK(manifest.description == "A tide table");
    CHECK(manifest.license.empty());
    CHECK(manifest.root == package.dir.path);

    REQUIRE(manifest.artifacts.size() == 3);
    const auto& library{manifest.artifacts[0]};
    CHECK(library.kind == package::artifact_kind::STATIC_LIB);
    CHECK(library.root == package.dir.path / "src" / "lib.gh");
    CHECK(library.emit_h);
    CHECK(library.emit.empty());
    const auto& exe{UNWRAP(manifest.find_artifact("tide"))};
    CHECK(exe.kind == package::artifact_kind::EXE);
    using package::emit_kind;
    CHECK(exe.emit == std::vector<emit_kind>{emit_kind::LLVM_IR, emit_kind::ASM, emit_kind::UIR});
    CHECK(exe.include_dirs ==
          std::vector<std::string>{(package.dir.path / "vendor" / "include").string()});
    CHECK(exe.defines == std::vector<std::string>{"WIDE=1"});
    CHECK(exe.libraries == std::vector<std::string>{"m"});
    CHECK(exe.search_dirs ==
          std::vector<std::filesystem::path>{package.dir.path / "vendor" / "lib"});
    CHECK(exe.c_runtime == "mingw");
    CHECK(exe.mingw_dir == package.dir.path / "vendor" / "mingw" / "lib");
    // Left out, the runtime is detected and comes from what ships with ghoti
    CHECK(library.c_runtime == "detect");
    CHECK(library.mingw_dir.empty());
    CHECK(manifest.artifacts[2].kind == package::artifact_kind::TESTS);
    CHECK(manifest.artifacts[2].c_runtime == "libc");
    CHECK(manifest.artifacts[2].libc_dir == package.dir.path / "vendor" / "libc");
    CHECK(exe.libc_dir.empty());

    // `debug` and `release` come first, each declared profile over what it inherits
    REQUIRE(manifest.profiles.size() == 4);
    CHECK(manifest.profiles[0].name == "debug");
    CHECK(manifest.profiles[0].mode == sema::optimize_mode::DEBUG);
    const auto& release{UNWRAP(manifest.find_profile("release"))};
    CHECK(release.mode == sema::optimize_mode::RELEASE_FAST);
    CHECK(release.strip);
    CHECK(release.lto);
    const auto& small{UNWRAP(manifest.find_profile("small"))};
    CHECK(small.mode == sema::optimize_mode::RELEASE_SMALL);
    CHECK(small.strip);
    CHECK(small.lto);
    const auto& checked{UNWRAP(manifest.find_profile("checked"))};
    CHECK(checked.mode == sema::optimize_mode::RELEASE_SAFE);
    CHECK_FALSE(checked.strip);
    CHECK_FALSE(checked.lto);
    CHECK(UNWRAP(checked.debug_info));
    // Left out, the mode decides
    CHECK_FALSE(static_cast<bool>(release.debug_info));
}

TEST_CASE("A manifest may set the compile-time seed") {
    const package_dir  seeded{with("    .comptime_seed = .some(42),")};
    std::ostringstream said;
    const auto         read{package::load(seeded.path(), said)};
    INFO(said.str());
    REQUIRE(read);
    CHECK(read->comptime_seed == stdx::option<u64>{42});

    const package_dir unseeded{with("")};
    CHECK_FALSE(UNWRAP(package::load(unseeded.path(), said)).comptime_seed);
}

TEST_CASE("An executable artifact may size its stack") {
    const package_dir  sized{with(R"(
    .artifacts = &.{
        .{ .name = "tide", .kind = .exe, .root = "main.gh", .stack_size = .some(33554432) },
        .{ .name = "checks", .kind = .tests, .root = "main.gh", .stack_size = .some(65536) },
        .{ .name = "plain", .kind = .exe, .root = "main.gh" },
    },)"),
                             {"main.gh"}};
    std::ostringstream said;
    const auto         loaded{package::load(sized.path(), said)};
    INFO(said.str());
    const auto& manifest{UNWRAP(loaded)};
    CHECK(UNWRAP(manifest.find_artifact("tide")).stack_size == stdx::option<u64>{33'554'432});
    CHECK(UNWRAP(manifest.find_artifact("checks")).stack_size == stdx::option<u64>{65'536});
    CHECK_FALSE(UNWRAP(manifest.find_artifact("plain")).stack_size);

    const auto empty{refused(with(R"(
    .artifacts = &.{ .{ .name = "tide", .kind = .exe, .root = "main.gh", .stack_size = .some(0) } },)"),
                             {"main.gh"})};
    CHECK(empty.contains("A stack size is at least one byte"));

    const auto library{refused(with(R"(
    .artifacts = &.{
        .{ .name = "tide", .kind = .static_lib, .root = "main.gh", .stack_size = .some(4096) },
    },)"),
                               {"main.gh"})};
    CHECK(library.contains("'tide' isn't an executable, so it has no stack to size"));
}

TEST_CASE("A manifest holds data and nothing else") {
    const auto bare{with("")};

    SECTION("Only `build` is imported") {
        CHECK(refused("import std;\n" + bare).contains("A manifest imports only 'build'"));
        CHECK(refused("import build as b;\npub const package: b.Package = .{ .name = \"a\", "
                      ".version = \"1.0.0\", .ghoti = \">=0.4.0\" };\n")
                  .contains("A manifest imports only 'build'"));
    }

    SECTION("Nothing is declared beside the package") {
        const std::string_view extra{
            GENERATE("const helper = fn(): i32 { return 1; };\n",
                     "const name = \"tide\";\n",
                     "extern const getenv: extern fn(name: ^c_char): ^c_char;\n",
                     "pub const other: build.Package = .{ .name = \"b\", .version = \"1.0.0\", "
                     ".ghoti = \">=0.4.0\" };\n")};
        CAPTURE(extra);
        CHECK(refused(bare + std::string{extra})
                  .contains("A manifest declares 'pub const package: build.Package' and nothing "
                            "else"));
    }

    SECTION("The package is a public constant of the schema's type") {
        const std::string_view declared{GENERATE(
            "const package: build.Package", "pub let package: build.Package", "pub const package")};
        CAPTURE(declared);
        const auto text{fmt::format("import build;\n{} = .{{ .name = \"a\", .version = "
                                    "\"1.0.0\", .ghoti = \">=0.4.0\" }};\n",
                                    declared)};
        CHECK(refused(text).contains("The package is declared 'pub const package: "
                                     "build.Package"));
    }

    SECTION("Its value is literals all the way down") {
        struct row {
            std::string_view field;
            std::string_view what;
        };
        const auto each{GENERATE(row{".description = .some(@typeName(u8)),", "a call"},
                                 row{".description = other,", "a name"},
                                 row{".description = .some(\"a\" ++ \"b\"),", "an operator"},
                                 row{".artifacts = &.{ build.Artifact{ .name = \"a\", .kind = "
                                     ".exe, .root = \"a.gh\" } },",
                                     "this expression"},
                                 row{".license = if (true) .none else .none,", "a branch"})};
        CAPTURE(each.field);
        const auto said{refused(with(each.field))};
        CHECK(said.contains(fmt::format("A manifest is data, which {} is not", each.what)));
        CHECK(said.contains("MANIFEST_NOT_DATA"));
    }
}

TEST_CASE("What a manifest gets wrong is reported where it is written") {
    SECTION("A field the schema doesn't have, by the compiler") {
        const auto said{refused(with("    .licence = .some(\"MIT\"),"))};
        CHECK(said.contains("unknown field: licence"));
        CHECK(said.contains("ghoti.gh:3:"));
    }

    SECTION("A version or a requirement nothing can read") {
        CHECK(refused("import build;\npub const package: build.Package = .{\n    .name = \"a\",\n"
                      "    .version = \"1.0\",\n    .ghoti = \">=0.4.0\",\n};\n")
                  .contains("'1.0' is not a version"));
        const auto said{
            refused("import build;\npub const package: build.Package = .{\n    .name = \"a\",\n"
                    "    .version = \"1.0.0\",\n    .ghoti = \"newest\",\n};\n")};
        CHECK(said.contains("'newest' is not a version requirement"));
        CHECK(said.contains("ghoti.gh:5:"));
    }

    SECTION("A compiler the package doesn't build with") {
        const auto said{
            refused("import build;\npub const package: build.Package = .{\n    .name = \"a\",\n"
                    "    .version = \"1.0.0\",\n    .ghoti = \">=99.0\",\n    .no_such_field = 1,\n"
                    "};\n")};
        // The requirement is read before anything is checked, so the unknown field isn't reached
        CHECK(said.contains("This package needs ghoti >=99.0"));
        CHECK_FALSE(said.contains("no_such_field"));
    }

    SECTION("An artifact with no source, or a name already taken") {
        const auto missing{
            refused(with("    .artifacts = &.{\n        .{ .name = \"tide\", .kind = .exe, .root = "
                         "\"src/main.gh\" },\n    },"))};
        CHECK(missing.contains("No source file 'src/main.gh' in the package's folder"));
        CHECK(missing.contains("ghoti.gh:8:"));

        const auto twice{refused(
            with("    .artifacts = &.{\n        .{ .name = \"tide\", .kind = .exe, .root = "
                 "\"a.gh\" },\n        .{ .name = \"tide\", .kind = .object, .root = \"a.gh\" },\n"
                 "    },"),
            {"a.gh"})};
        CHECK(twice.contains("The package already has an artifact named 'tide'"));
        CHECK(twice.contains("ghoti.gh:9:"));

        // One of the two says which targets it is for, and the other is for every target
        const auto overlapping{refused(
            with("    .artifacts = &.{\n        .{ .name = \"tide\", .kind = .exe, .root = "
                 "\"a.gh\", .when = .{ .os = .windows } },\n        .{ .name = \"tide\", .kind = "
                 ".exe, .root = \"a.gh\" },\n    },"),
            {"a.gh"})};
        CHECK(overlapping.contains("artifacts share a name only when each says with 'when'"));
    }

    SECTION("Artifacts that share a name, each for its own targets") {
        const package_dir package{
            with("    .artifacts = &.{\n        .{ .name = \"tide\", .kind = .exe, .root = "
                 "\"win.gh\", .when = .{ .os = .windows } },\n        .{ .name = \"tide\", "
                 ".kind = .exe, .root = \"posix.gh\", .when = .{ .none_of = &.{ .{ .os = "
                 ".windows } } } },\n    },"),
            {"win.gh", "posix.gh"}};
        std::ostringstream said;
        const auto         loaded{package::load(package.path(), said)};
        INFO(said.str());
        const auto& manifest{UNWRAP(loaded)};
        REQUIRE(manifest.artifacts.size() == 2);
        const auto windows{target::target_facts::resolve("x86_64-pc-windows-msvc")};
        const auto linux{target::target_facts::resolve("x86_64-unknown-linux-gnu")};
        CHECK(UNWRAP(manifest.find_artifact("tide", windows)).root.filename() == "win.gh");
        CHECK(UNWRAP(manifest.find_artifact("tide", linux)).root.filename() == "posix.gh");
    }

    SECTION("A profile that inherits from nothing, or from itself") {
        CHECK(refused(with("    .profiles = &.{ .{ .name = \"fast\", .inherits = .some(\"quick\") "
                           "} },"))
                  .contains("The package has no profile named 'quick'"));
        CHECK(refused(with("    .profiles = &.{\n        .{ .name = \"a\", .inherits = "
                           ".some(\"b\") },\n        .{ .name = \"b\", .inherits = .some(\"a\") "
                           "},\n    },"))
                  .contains("inherits from itself"));
    }
}

TEST_CASE("A package is found from any folder inside it") {
    const package_dir package{with(""), {"src/deep/main.gh"}};
    CHECK(UNWRAP(package::find_manifest(package.dir.path / "src" / "deep")) == package.path());
    CHECK(UNWRAP(package::find_manifest(package.dir.path)) == package.path());
}

} // namespace ghoti::tests
