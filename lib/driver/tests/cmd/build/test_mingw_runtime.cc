#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <stdx/option.hh>

#include "compiler/codegen/linker.hh"
#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"
#include "driver/cmd/build/executable.hh"
#include "driver/cmd/build/library.hh"
#include "driver/cmd/build/object.hh"
#include "driver/cmd/c_headers.hh"
#include "ghoti/config.h"
#include "support/env.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view TRIPLE{"x86_64-w64-windows-gnu"};

// As MinGW gcc builds C: `printf` is libmingwex's `__mingw_printf`, flushed only by `exit`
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
@[align(64)] threadlocal let mut aligned: u8 = 0;

pub const main = fn(): u8 {
    if (@intFromPtr(^aligned) % 64 != 0) return 1;
    seed += 1;
    return @intCast(u8, from_c(seed));
};
)"};

// A ghoti library with a thread-local, whose `build-obj` or `build-lib` output brings a weak copy
constexpr std::string_view COUNTER{R"(
threadlocal let mut hits: c_int = 40;

export("bump") const bump = fn(): c_int {
    hits += 1;
    return hits;
};
)"};
constexpr std::string_view COUNTED_PROGRAM{R"(
extern("fromc", "from_c") const from_c: fn(x: c_int): c_int;
extern("fromc", "bump") const bump: fn(): c_int;

threadlocal let mut seed: c_int = 0;
@[align(64)] threadlocal let mut aligned: u8 = 0;

pub const main = fn(): u8 {
    if (@intFromPtr(^aligned) % 64 != 0) return 1;
    seed += bump();
    return @intCast(u8, from_c(seed));
};
)"};

// Links the C library built against `c_include` with the runtime in `mingw_dir`, then runs it
auto run_with_runtime(const stdx::option<std::filesystem::path>& mingw_dir,
                      const std::filesystem::path&               c_include) -> void {
    const std::string_view counter{GENERATE(as<std::string_view>{}, "none", "object", "library")};
    CAPTURE(counter);
    codegen::llvm_scope           scope;
    tempdir                       dir{"mingw_runtime_e2e"};
    const target::target_options  target_opts{.triple_str = std::string{TRIPLE}};
    dir.write("fromc.c", LIBRARY);
    dir.write("main.gh", counter == "none" ? PROGRAM : COUNTED_PROGRAM);
    dir.write("counter.gh", COUNTER);
    std::vector<std::filesystem::path> counted;
    if (counter == "object") {
        counted.emplace_back(dir.path / "counter.o");
        cmd::build_obj built{{.input_path  = dir.path / "counter.gh",
                              .output_path = counted.back(),
                              .target_opts = target_opts}};
        REQUIRE(built.execute());
    } else if (counter == "library") {
        counted.emplace_back(dir.path / "libcounter.a");
        cmd::build_lib built{{.input_path  = dir.path / "counter.gh",
                              .output_path = counted.back(),
                              .target_opts = target_opts}};
        REQUIRE(built.execute());
    }

    // The C library, compiled against MinGW headers and archived as gcc would
    cmd::c_header_options headers{.no_system_includes = true};
    headers.system_include_dirs.emplace_back(c_include.string());
    cmd::c_header_translator translator{headers, std::string{TRIPLE}, dir.path / ".ghoti-cache"};
    const auto        object{UNWRAP(translator.compiled(dir.path / "fromc.c", {.level = "0"}))};
    const std::vector members{object};
    REQUIRE(codegen::create_static_library(dir.path / "libfromc.a", members, target_opts));

    const auto     exe{dir.path / "main.exe"};
    cmd::build_exe build{{.input_path    = dir.path / "main.gh",
                          .output_path   = exe,
                          .target_opts   = target_opts,
                          .extra_objects = counted,
                          .library_paths = {dir.path},
                          .mingw_dir     = mingw_dir}};
    REQUIRE(build.execute());

    piped_process     run{mock_argv{exe.string()}};
    const auto        code{run.close_stdin_and_wait()};
    const std::string printed{string_utils::read_stream(run.stdout_stream())};
    INFO(printed);
    CHECK(UNWRAP(code) == 42U);
    CHECK(printed.contains("from c 41"));
    CHECK(printed.contains("bye from atexit"));
}

} // namespace

#if GHOTI_WINDOWS
TEST_CASE("A library MinGW's headers built runs with the MinGW runtime ghoti ships") {
    // The build names Zig's MinGW headers here, which match the runtime it ships
    run_with_runtime(stdx::none, UNWRAP(get_env_path("GHOTI_TEST_C_INCLUDE")));
}
#endif

// Opt-in: links against the MinGW lib folder `GHOTI_TEST_MINGW_DIR` names, `include` beside it
TEST_CASE("A library MinGW's headers built runs with an installed MinGW runtime",
          "[.mingw-runtime]") {
    const auto named{get_env_path("GHOTI_TEST_MINGW_DIR")};
    if (!named) { SKIP("name a MinGW lib folder in GHOTI_TEST_MINGW_DIR"); }
#if !GHOTI_WINDOWS
    SKIP("the program this links only runs on Windows");
#endif
    run_with_runtime(*named, named->parent_path() / "include");
}

} // namespace ghoti::tests
