#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/codegen/linker.hh"
#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/c_headers.hh"
#include "ghoti/config.h"
#include "support/env.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view TRIPLE{"x86_64-w64-windows-gnu"};

// What MinGW gcc makes of a C library: `printf` is `__mingw_printf` from libmingwex, and the
// handler runs only if the runtime's `exit` ends the program
constexpr std::string_view LIBRARY{R"(
#define __USE_MINGW_ANSI_STDIO 1
#include <stdio.h>
#include <stdlib.h>

static void bye(void) { printf("bye from atexit\n"); }

int from_c(int x) {
    atexit(bye);
    printf("from c %d\n", x);
    return x + 1;
}
)"};

// A thread-local too, whose TLS directory the runtime's own `tlssup.o` also defines
constexpr std::string_view PROGRAM{R"(
extern("fromc", "from_c") const from_c: fn(x: c_int): c_int;

threadlocal let mut seed: c_int = 40;

pub const main = fn(): u8 {
    seed += 1;
    return @intCast(u8, from_c(seed));
};
)"};

} // namespace

// Opt-in: links against the MinGW install whose lib folder `GHOTI_TEST_MINGW_DIR` names, such as
// w64devkit's `lib`, with its headers in the `include` beside it
TEST_CASE("A library MinGW's headers built runs with the MinGW runtime", "[.mingw-runtime]") {
    const auto named{get_env_path("GHOTI_TEST_MINGW_DIR")};
    if (!named) { SKIP("name a MinGW lib folder in GHOTI_TEST_MINGW_DIR"); }
#if !GHOTI_WINDOWS
    SKIP("the program this links only runs on Windows");
#endif
    codegen::llvm_scope scope;
    tempdir             dir{"mingw_runtime_e2e"};
    dir.write("fromc.c", LIBRARY);
    dir.write("main.gh", PROGRAM);

    // The C library, compiled against the install's own headers and archived as gcc would
    cmd::c_header_options headers{.no_system_includes = true};
    headers.system_include_dirs.emplace_back((named->parent_path() / "include").string());
    cmd::c_header_translator translator{headers, std::string{TRIPLE}, dir.path / ".ghoti-cache"};
    const auto               object{UNWRAP(translator.compiled(dir.path / "fromc.c", "0"))};
    const std::vector        members{object};
    REQUIRE(codegen::create_static_library(
        dir.path / "libfromc.a", members, {.triple_str = std::string{TRIPLE}}));

    const auto     exe{dir.path / "main.exe"};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .target_opts   = {.triple_str = std::string{TRIPLE}},
                          .library_paths = {dir.path},
                          .mingw_dir     = *named}};
    REQUIRE(build.execute());

    piped_process     run{mock_argv{exe.string()}};
    const auto        code{run.close_stdin_and_wait()};
    const std::string printed{std::istreambuf_iterator<char>{run.stdout_stream()}, {}};
    INFO(printed);
    CHECK(UNWRAP(code) == 42U);
    CHECK(printed.contains("from c 41"));
    CHECK(printed.contains("bye from atexit"));
}

} // namespace ghoti::tests
