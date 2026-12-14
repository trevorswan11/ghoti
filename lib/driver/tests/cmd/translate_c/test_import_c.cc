#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/error.hh"
#include "driver/cmd/build/analyze.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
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

#ifdef _WIN32
constexpr bool HOST_IS_WINDOWS{true};
#else
constexpr bool HOST_IS_WINDOWS{false};
#endif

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
    const auto               translated{UNWRAP(first.translated("shapes.h", dir.path, {}))};
    CHECK(first.translations() == 1);
    CHECK(path_utils::read_file(translated).contains("pub const Rect = extern struct"));
    CHECK(UNWRAP(first.translated("shapes.h", dir.path, {})) == translated);
    CHECK(first.translations() == 1);

    SECTION("A later build finds it") {
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.translated("shapes.h", dir.path, {})) == translated);
        CHECK(later.translations() == 0);
    }

    SECTION("A header it includes changed") {
        dir.write("point.h", "typedef struct Point { long long x; long long y; } Point;\n");
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.translated("shapes.h", dir.path, {})) == translated);
        CHECK(later.translations() == 1);
        CHECK(path_utils::read_file(translated).contains("c_longlong"));
    }

    SECTION("Read another way, it is another module") {
        auto wide{ALONE};
        wide.defines.emplace_back("WIDE");
        cmd::c_header_translator other{wide, {}, cache};
        CHECK(UNWRAP(other.translated("shapes.h", dir.path, {})) != translated);
        CHECK(other.translations() == 1);

        cmd::c_header_translator elsewhere{ALONE, "aarch64-unknown-linux-gnu", cache};
        CHECK(UNWRAP(elsewhere.translated("shapes.h", dir.path, {})) != translated);
    }

    SECTION("A header that isn't there") {
        const auto missing{first.translated("nothing.h", dir.path, {})};
        REQUIRE_FALSE(missing);
        CHECK(missing.error().get_error() == mod::error::C_HEADER_NOT_FOUND);
    }
}

TEST_CASE("An import names the library its header's declarations are linked from") {
    tempdir dir{"import_c_library"};
    dir.write("vendor/db.h",
              "#include \"inner/types.h\"\n#include <stdio.h>\n#include <other.h>\n"
              "int db_open(const char* path);\n");
    dir.write("vendor/inner/types.h", "int db_version(void);\n");
    // Stand-ins for a C library's header and another library's, both found as system headers
    dir.write("sys/stdio.h", "int puts(const char* text);\n");
    dir.write("sys/other.h", "int other_call(void);\n");
    auto headers{ALONE};
    headers.system_include_dirs.emplace_back((dir.path / "sys").string());
    const auto cache{dir.path / ".ghoti-cache"};
    const auto read{[&](std::string_view triple, std::string_view library) {
        cmd::c_header_translator translator{headers, std::string{triple}, cache};
        return UNWRAP(translator.translated("vendor/db.h", dir.path, library));
    }};

    // The header and what is beside or below it, and nothing another folder declares
    const auto linux_path{read("x86_64-unknown-linux-gnu", "sqlite3")};
    const auto on_linux{path_utils::read_file(linux_path)};
    INFO(on_linux);
    CHECK(on_linux.contains("pub extern(\"sqlite3\") const db_open:"));
    CHECK(on_linux.contains("pub extern(\"sqlite3\") const db_version:"));
    CHECK(on_linux.contains("pub extern const other_call:"));
    // The C library is linked without being named, except where ghoti links none
    CHECK(on_linux.contains("pub extern const puts:"));
    const auto on_windows{path_utils::read_file(read("x86_64-pc-windows-msvc", "sqlite3"))};
    INFO(on_windows);
    CHECK(on_windows.contains("pub extern(\"sqlite3\") const db_open:"));
    CHECK(on_windows.contains("pub extern(\"ucrtbase\") const puts:"));
    CHECK(on_windows.contains("pub extern const other_call:"));

    // Linked from somewhere else, or from nowhere named, it is another module
    const auto unnamed_path{read("x86_64-unknown-linux-gnu", {})};
    CHECK(unnamed_path != linux_path);
    CHECK(read("x86_64-unknown-linux-gnu", "sqlite4") != linux_path);
    CHECK(path_utils::read_file(unnamed_path).contains("pub extern const db_open:"));
    const auto bare_windows{path_utils::read_file(read("x86_64-pc-windows-msvc", {}))};
    CHECK(bare_windows.contains("pub extern const db_open:"));
    CHECK(bare_windows.contains("pub extern(\"ucrtbase\") const puts:"));

    // A C library header imported by its own name is the C library's too
    cmd::c_header_translator direct{headers, "x86_64-pc-windows-msvc", cache};
    const auto libc{path_utils::read_file(UNWRAP(direct.translated("stdio.h", dir.path, {})))};
    INFO(libc);
    CHECK(libc.contains("pub extern(\"ucrtbase\") const puts:"));
}

TEST_CASE("A header of the project's own is never taken for the C library's") {
    tempdir dir{"import_c_own_string"};
    dir.write("api.h", "#include \"string.h\"\nint api_call(void);\n");
    dir.write("string.h", "int own_length(const char* text);\n");
    cmd::c_header_translator translator{ALONE, "x86_64-pc-windows-msvc", dir.path / ".cache"};
    const auto               source{
        path_utils::read_file(UNWRAP(translator.translated("api.h", dir.path, "api")))};
    INFO(source);
    CHECK(source.contains("pub extern(\"api\") const own_length:"));
    CHECK(source.contains("pub extern(\"api\") const api_call:"));
}

TEST_CASE("@[link] on an import links a program against the library it names") {
    codegen::llvm_scope scope;
    tempdir             dir{"import_c_link_attr"};
    dir.write("lib.gh", "export const add = fn(a: i32, b: i32): i32 { return a +% b; };\n");
    dir.write("main.gh", R"(
@[link("adder")] import c "adder.h" as adder;

pub const main = fn(): i32 {
    return adder.add(40, 2);
};
)");
    const auto     library{dir.path / fmt::format("{}adder{}",
                                                  HOST_IS_WINDOWS ? "" : "lib",
                                                  codegen::get_default_output_extension(
                                                      codegen::output_type::DYNAMIC_LIBRARY))};
    cmd::build_lib shared{{.input_path  = dir.path / "lib.gh",
                           .output_path = library,
                           .dynamic     = true,
                           .emit_h_path = dir.path / "adder.h"}};
    REQUIRE(shared.execute());

    // No `-l` names the library: the import does, and the folder is only where to look for it
    const auto     exe{exe_in(dir)};
    cmd::build_exe client{{.input_path    = dir.path / "main.gh",
                           .output_path   = exe,
                           .library_paths = {dir.path.string()},
                           .c_headers     = ALONE}};
    REQUIRE(client.execute());
    if (HOST_IS_WINDOWS) { CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 42); }

    // On a declaration, or an import of ghoti source, the attribute has nothing to say
    dir.write("main.gh", "@[link(\"adder\")] const one = 1;\npub const main = fn(): void {};\n");
    std::ostringstream said;
    CHECK_FALSE(analyzes(dir, said));
    CHECK(said.str().contains("link"));
}

} // namespace ghoti::tests
