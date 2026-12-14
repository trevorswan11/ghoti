#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "driver/package/edit.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto added(std::string_view text) -> std::string {
    return UNWRAP(package::with_dependency(text, "common", "../common"));
}

} // namespace

TEST_CASE("A dependency is added to a manifest without touching the rest of it") {
    SECTION("After the last one, with the indentation the list has") {
        CHECK(added("import build;\n\n// Tides.\npub const package: build.Package = .{\n"
                    "  .name = \"tide\", // short\n"
                    "  .dependencies = &.{\n"
                    "      .{ .name = \"zlib\", .path = .some(\"../zlib\") }, // compression\n"
                    "  },\n};\n") ==
              "import build;\n\n// Tides.\npub const package: build.Package = .{\n"
              "  .name = \"tide\", // short\n"
              "  .dependencies = &.{\n"
              "      .{ .name = \"zlib\", .path = .some(\"../zlib\") }, // compression\n"
              "      .{ .name = \"common\", .path = .some(\"../common\") },\n"
              "  },\n};\n");
    }

    SECTION("After a last one that has no comma") {
        CHECK(added("pub const package: build.Package = .{\n    .dependencies = &.{\n"
                    "        .{ .name = \"zlib\", .path = .some(\"../zlib\") }\n    },\n};\n") ==
              "pub const package: build.Package = .{\n    .dependencies = &.{\n"
              "        .{ .name = \"zlib\", .path = .some(\"../zlib\") },\n"
              "        .{ .name = \"common\", .path = .some(\"../common\") },\n    },\n};\n");
    }

    SECTION("Into a list on one line") {
        CHECK(added("pub const package: build.Package = .{\n"
                    "    .dependencies = &.{ .{ .name = \"zlib\", .path = .some(\"z\") } },\n"
                    "};\n") ==
              "pub const package: build.Package = .{\n"
              "    .dependencies = &.{ .{ .name = \"zlib\", .path = .some(\"z\") }, .{ .name = "
              "\"common\", .path = .some(\"../common\") } },\n};\n");
    }

    SECTION("Into an empty list") {
        CHECK(added("pub const package: build.Package = .{\n    .dependencies = &.{},\n};\n") ==
              "pub const package: build.Package = .{\n    .dependencies = &.{\n"
              "        .{ .name = \"common\", .path = .some(\"../common\") },\n    },\n};\n");
    }

    SECTION("As a new field after the compiler requirement") {
        CHECK(added("pub const package: build.Package = .{\n    .name = \"tide\",\n"
                    "    .ghoti = \">=0.4.0\", // any 0.4\n    .artifacts = &.{},\n};\n") ==
              "pub const package: build.Package = .{\n    .name = \"tide\",\n"
              "    .ghoti = \">=0.4.0\", // any 0.4\n    .dependencies = &.{\n"
              "        .{ .name = \"common\", .path = .some(\"../common\") },\n    },\n"
              "    .artifacts = &.{},\n};\n");
    }

    SECTION("As a new field of a package written on one line") {
        CHECK(
            added("pub const package: build.Package = .{ .name = \"tide\", .ghoti = \"1\" };\n") ==
            "pub const package: build.Package = .{ .name = \"tide\", .ghoti = \"1\", "
            ".dependencies = &.{ .{ .name = \"common\", .path = .some(\"../common\") } } };\n");
    }
}

TEST_CASE("A manifest that can't be followed is left alone") {
    CHECK_FALSE(package::with_dependency("pub const package = ;", "a", "b"));
    CHECK_FALSE(package::with_dependency("pub const other: i32 = 1;\n", "a", "b"));
    CHECK_FALSE(package::with_dependency(
        "pub const package: build.Package = .{ .dependencies = deps };\n", "a", "b"));
}

} // namespace ghoti::tests
