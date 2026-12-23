#include <chrono>
#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/c_headers.hh"
#include "driver/cmd/package.hh"
#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

// Compiled with no C library but the compiler's own headers, so every machine builds the same
const cmd::c_header_options ALONE{.no_system_includes = true};

constexpr std::string_view HEADER{"int add(int a, int b);\n"};
constexpr std::string_view SOURCE{R"(
#include <stddef.h>
#include "helper.h"

#ifndef EXTRA
#define EXTRA 0
#endif

int add(int a, int b) {
    size_t more = EXTRA;
    return a + b + (int)more;
}
)"};
constexpr std::string_view MAIN{R"(
import c "helper.h" as helper;

pub const main = fn(): i32 {
    return helper.add(40, 1);
};
)"};

[[nodiscard]] auto exe_in(const tempdir& dir) -> std::filesystem::path {
    return dir.path / (std::string{"main"} + std::string{codegen::get_default_output_extension(
                                                 codegen::output_type::EXECUTABLE)});
}

} // namespace

TEST_CASE("A C source among a build's inputs is compiled and linked into the program") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"compile_c_links"};
    dir.write("inc/helper.h", HEADER);
    dir.write("helper.c", SOURCE);
    dir.write("main.gh", MAIN);

    auto headers{ALONE};
    headers.include_dirs.emplace_back((dir.path / "inc").string());
    headers.defines.emplace_back("EXTRA=1");
    const auto     exe{exe_in(dir)};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .extra_objects = {dir.path / "helper.c"},
                          .c_headers     = headers}};
    REQUIRE(build.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 42);

    // Alone, it is the object a build of nothing else writes
    const auto     object{dir.path / "helper.o"};
    cmd::build_obj alone{
        {.output_path = object, .extra_objects = {dir.path / "helper.c"}, .c_headers = headers}};
    REQUIRE(alone.execute());
    CHECK(path_utils::is_file(object));
}

TEST_CASE("A build with --lto compiles its C sources to bitcode and links them with the program") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"compile_c_lto"};
    dir.write("inc/helper.h", HEADER);
    dir.write("helper.c", SOURCE);
    dir.write("main.gh", MAIN);
    auto headers{ALONE};
    headers.include_dirs.emplace_back((dir.path / "inc").string());

    const auto     exe{exe_in(dir)};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .target_opts   = {.level = target::opt_level::O2},
                          .opt_opts      = {.level = target::opt_level::O2, .lto = true},
                          .extra_objects = {dir.path / "helper.c"},
                          .lto           = true,
                          .c_headers     = headers}};
    REQUIRE(build.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 41);

    // The bitcode is kept in the project's cache, apart from the object a build without LTO makes
    cmd::c_header_translator later{headers, {}, dir.path / ".ghoti-cache"};
    CHECK(UNWRAP(later.compiled(dir.path / "helper.c", {.level = "2", .bitcode = true}))
              .extension() == ".bc");
    CHECK(later.compilations() == 0);
}

TEST_CASE("ghoti build-exe compiles a C input on its own command line") {
    // A process of its own, where nothing has registered LLVM's targets ahead of clang
    const tempdir dir{"compile_c_cli"};
    dir.write("inc/helper.h", HEADER);
    dir.write("helper.c", SOURCE);
    dir.write("main.gh", MAIN);
    const auto exe{exe_in(dir)};
    const auto built{spawn_child(mock_argv{ghoti_binary_path().string(),
                                           "build-exe",
                                           (dir.path / "main.gh").string(),
                                           (dir.path / "helper.c").string(),
                                           "-o",
                                           exe.string(),
                                           "-I",
                                           (dir.path / "inc").string(),
                                           "--no-system-includes",
                                           "--c-flag=-DEXTRA=2"},
                                 std::chrono::minutes{2})};
    REQUIRE(UNWRAP(built) == 0);
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 43);
}

TEST_CASE("A C source is compiled again only when what it was made from changes") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"compile_c_cache"};
    dir.write("helper.h", HEADER);
    dir.write("helper.c", SOURCE);
    const auto cache{dir.path / ".ghoti-cache"};

    cmd::c_header_translator first{ALONE, {}, cache};
    const auto               object{UNWRAP(first.compiled(dir.path / "helper.c", {.level = "0"}))};
    CHECK(first.compilations() == 1);
    CHECK(object.extension() == ".o");
    CHECK(UNWRAP(first.compiled(dir.path / "helper.c", {.level = "0"})) == object);
    CHECK(first.compilations() == 1);

    SECTION("A later build finds it") {
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.compiled(dir.path / "helper.c", {.level = "0"})) == object);
        CHECK(later.compilations() == 0);
    }

    SECTION("A header it includes changed") {
        dir.write("helper.h", "int add(int a, int b);\nint other(void);\n");
        cmd::c_header_translator later{ALONE, {}, cache};
        CHECK(UNWRAP(later.compiled(dir.path / "helper.c", {.level = "0"})) == object);
        CHECK(later.compilations() == 1);
    }

    SECTION("Compiled another way, it is another object") {
        cmd::c_header_translator faster{ALONE, {}, cache};
        CHECK(UNWRAP(faster.compiled(dir.path / "helper.c", {.level = "2"})) != object);
        CHECK(UNWRAP(faster.compiled(dir.path / "helper.c", {.level = "0", .debug_info = true})) !=
              object);

        auto flagged{ALONE};
        flagged.flags.emplace_back("-fwrapv");
        cmd::c_header_translator wrapping{flagged, {}, cache};
        CHECK(UNWRAP(wrapping.compiled(dir.path / "helper.c", {.level = "0"})) != object);

        cmd::c_header_translator elsewhere{ALONE, "aarch64-unknown-linux-gnu", cache};
        CHECK(UNWRAP(elsewhere.compiled(dir.path / "helper.c", {.level = "0"})) != object);
    }
}

TEST_CASE("A C source clang refuses stops the build with what clang said") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"compile_c_error"};
    dir.write("helper.c", "int add(int a, int b) { return a + missing; }\n");
    dir.write("main.gh", "pub const main = fn(): i32 { return 0; };\n");

    std::ostringstream said;
    cmd::build_exe     build{{.input_path    = dir.path / "main.gh",
                              .output_path   = exe_in(dir),
                              .extra_objects = {dir.path / "helper.c"},
                              .c_headers     = ALONE},
                             said};
    CHECK(UNWRAP_ERR(build.execute()) == clap::error::C_SOURCE_FAILED);
    INFO(said.str());
    CHECK(said.str().contains("helper.c:1:"));
    CHECK(said.str().contains("missing"));
}

TEST_CASE("A package's artifact compiles the C sources its manifest lists") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"compile_c_package"};
    dir.write("app/ghoti.gh", R"(import build;

pub const package: build.Package = .{
    .name = "app",
    .version = "0.1.0",
    .ghoti = ">=0.4.0",
    .artifacts = &.{.{
        .name = "app",
        .kind = .exe,
        .root = "main.gh",
        .c = .{
            .include_dirs = &.{"native"},
            .sources = &.{"native/helper.c"},
            .flags = &.{"-DEXTRA=1"},
        },
    }},
};
)");
    dir.write("app/native/helper.h", HEADER);
    dir.write("app/native/helper.c", SOURCE);
    dir.write("app/main.gh", MAIN);

    cmd::packages::options opts{.what = cmd::packages::action::RUN,
                                .from = (dir.path / "app").string()};
    opts.shared.c_headers.no_system_includes = true;
    std::ostringstream said;
    const auto         result{cmd::package_cmd{std::move(opts), said}.execute()};
    INFO(said.str());
    CHECK((result ? 0 : static_cast<u64>(result.error())) == 42);
}

// Only Windows links no C runtime of its own, and the program has to run to show it linked
#ifdef _WIN32
TEST_CASE("What a C object calls from the C library is linked from the C runtime on Windows") {
    const codegen::llvm_scope scope;
    // Under LTO the object is bitcode, read for its calls all the same
    const bool lto{GENERATE(false, true)};
    CAPTURE(lto);
    const tempdir dir{"compile_c_runtime"};
    // Declared by hand, since the machine may have no C library headers to include
    dir.write("measure.c", R"(
unsigned long long strlen(const char* text);
void* malloc(unsigned long long size);
void free(void* block);

int measure(void) {
    char* block = malloc(8);
    if (!block) { return -1; }
    free(block);
    return (int)strlen("four");
}
)");
    dir.write("main.gh", R"(
extern const measure: extern fn(): c_int;

pub const main = fn(): i32 {
    return measure();
};
)");
    const auto     exe{exe_in(dir)};
    const auto     level{lto ? target::opt_level::O2 : target::opt_level::O0};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .target_opts   = {.level = level},
                          .opt_opts      = {.level = level, .lto = lto},
                          .extra_objects = {dir.path / "measure.c"},
                          .lto           = lto,
                          .c_headers     = ALONE}};
    REQUIRE(build.execute());
    CHECK(UNWRAP(spawn_child(mock_argv{exe.string()})) == 4);
}
#endif

} // namespace ghoti::tests
