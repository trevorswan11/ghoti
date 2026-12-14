#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/error.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/c_headers.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Read with no C library but the compiler's own headers, so every machine reads the same thing
const cmd::c_header_options ALONE{.no_system_includes = true};

constexpr std::string_view SHAPES{R"(
#include "point.h"

/* A rectangle by two of its corners. */
typedef struct Rect {
    Point low;
    Point high;
} Rect;

#ifdef WIDE
typedef long long area_t;
#else
typedef int area_t;
#endif

#define SIDES 4
)"};

constexpr std::string_view POINT{"typedef struct Point { int x; int y; } Point;\n"};

[[nodiscard]] auto exe_in(const tempdir& dir) -> std::filesystem::path {
    return dir.path / (std::string{"main"} + std::string{codegen::get_default_output_extension(
                                                 codegen::output_type::EXECUTABLE)});
}

// Whether `main.gh` in `dir` analyzes, with what it reports left in `said`
[[nodiscard]] auto analyzes(const tempdir&        dir,
                            std::ostringstream&   said,
                            cmd::c_header_options headers = ALONE) -> bool {
    cmd::analyze_cmd analyze{
        {.input_path = dir.path / "main.gh", .c_headers = std::move(headers)}, false, said};
    return static_cast<bool>(analyze.execute());
}

} // namespace

TEST_CASE("import c reads a header into a module a program links against") {
    codegen::llvm_scope scope;
    tempdir             dir{"import_c_links"};
    dir.write("lib.gh", R"(
const Point = extern struct { x: i32, y: i32 };

export const add = fn(a: i32, b: i32): i32 {
    return a + b;
};

export const span = fn(a: ^Point, b: ^Point): i32 {
    return (b.x - a.x) + (b.y - a.y);
};
)");
    dir.write("main.gh", R"(
import c "api.h" as api;

pub const main = fn(): i32 {
    let a: api.Point = .{ .x = 1, .y = 2 };
    let b: api.Point = .{ .x = 4, .y = 6 };
    if (api.add(40, 2) != 42) { return 1; }
    if (api.span(^a, ^b) != 7) { return 2; }
    return 0;
};
)");

    const auto     object{dir.path / "lib.o"};
    cmd::build_obj library{{.input_path  = dir.path / "lib.gh",
                            .output_path = object,
                            .emit_h_path = dir.path / "api.h"}};
    REQUIRE(library.execute());

    const auto     exe{exe_in(dir)};
    cmd::build_exe client{{.input_path    = dir.path / "main.gh",
                           .output_path   = exe,
                           .extra_objects = {object},
                           .c_headers     = ALONE}};
    REQUIRE(client.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 0);

    // The translation is a file of the project's own cache, which ignores itself
    CHECK(path_utils::is_file(dir.path / ".ghoti-cache" / ".gitignore"));
    CHECK(std::filesystem::is_directory(dir.path / ".ghoti-cache" / "c"));
}

TEST_CASE("import c takes the build's include directories and macros") {
    tempdir dir{"import_c_flags"};
    dir.write("inc/shapes.h", SHAPES);
    dir.write("inc/point.h", POINT);
    dir.write("main.gh", R"(
import c "shapes.h" as shapes;

comptime {
    @assert(shapes.SIDES == 4);
    @assert(@sizeOf(shapes.area_t) == 8);
    @assert(@sizeOf(shapes.Rect) == 16);
}

pub const main = fn(): void {};
)");

    std::ostringstream not_found;
    CHECK_FALSE(analyzes(dir, not_found));
    CHECK(not_found.str().contains("No C header 'shapes.h'"));

    auto headers{ALONE};
    headers.include_dirs.emplace_back((dir.path / "inc").string());
    std::ostringstream narrow;
    CHECK_FALSE(analyzes(dir, narrow, headers));

    headers.defines.emplace_back("WIDE");
    std::ostringstream wide;
    INFO(wide.str());
    CHECK(analyzes(dir, wide, headers));
}

TEST_CASE("The same C header is one module wherever it is imported") {
    tempdir dir{"import_c_identity"};
    dir.write("point.h", POINT);
    dir.write("helper.gh", R"(
import c "point.h" as c;

pub const sum = fn(p: c.Point): i32 {
    return p.x + p.y;
};
)");
    dir.write("main.gh", R"(
import "helper.gh" as helper;

pub const main = fn(): i32 {
    import c "point.h" as mine;
    let p: mine.Point = .{ .x = 1, .y = 2 };
    return helper.sum(p);
};
)");

    std::ostringstream said;
    INFO(said.str());
    CHECK(analyzes(dir, said));
}

TEST_CASE("A C header that can't be read is an error at its import") {
    tempdir dir{"import_c_errors"};
    dir.write("broken.h", "typedef struct { unknown_t field; } Broken;\n");
    dir.write("main.gh", "import c \"broken.h\" as broken;\npub const main = fn(): void {};\n");

    std::ostringstream said;
    CHECK_FALSE(analyzes(dir, said));
    CHECK(said.str().contains("'broken.h' could not be read as C"));
    CHECK(said.str().contains("broken.h:1:18: unknown type name 'unknown_t'"));
    CHECK(said.str().contains("main.gh:1:"));
}

TEST_CASE("A translated header is read again only when what it was made from changes") {
    tempdir dir{"import_c_cache"};
    dir.write("shapes.h", SHAPES);
    dir.write("point.h", POINT);
    const auto cache{dir.path / ".ghoti-cache"};

    cmd::c_header_translator first{ALONE, {}, cache};
    const auto               translated{UNWRAP(first.translated("shapes.h", dir.path))};
    CHECK(first.translations() == 1);
    CHECK(path_utils::read_file(translated).contains("pub const Rect = extern struct"));
    CHECK(UNWRAP(first.translated("shapes.h", dir.path)) == translated);
    CHECK(first.translations() == 1);

    SECTION("A later build finds it") {
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.translated("shapes.h", dir.path)) == translated);
        CHECK(later.translations() == 0);
    }

    SECTION("A header it includes changed") {
        dir.write("point.h", "typedef struct Point { long long x; long long y; } Point;\n");
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.translated("shapes.h", dir.path)) == translated);
        CHECK(later.translations() == 1);
        CHECK(path_utils::read_file(translated).contains("c_longlong"));
    }

    SECTION("Read another way, it is another module") {
        auto wide{ALONE};
        wide.defines.emplace_back("WIDE");
        cmd::c_header_translator other{wide, {}, cache};
        CHECK(UNWRAP(other.translated("shapes.h", dir.path)) != translated);
        CHECK(other.translations() == 1);

        cmd::c_header_translator elsewhere{ALONE, "aarch64-unknown-linux-gnu", cache};
        CHECK(UNWRAP(elsewhere.translated("shapes.h", dir.path)) != translated);
    }

    SECTION("A header that isn't there") {
        const auto missing{first.translated("nothing.h", dir.path)};
        REQUIRE_FALSE(missing);
        CHECK(missing.error().get_error() == mod::error::C_HEADER_NOT_FOUND);
    }
}

} // namespace ghoti::tests
