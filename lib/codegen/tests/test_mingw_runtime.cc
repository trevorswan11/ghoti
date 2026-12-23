#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/enum.hh>
#include <stdx/harness/hooks.hh>
#include <stdx/option.hh>

#include "codegen/linker.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "ghoti/config.h"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/subprocess.hh" // IWYU pragma: keep
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view X86_64{"x86_64-w64-windows-gnu"};

// A fake MinGW runtime: its `exit` adds 100, plus 10 when `libmingw32`'s `__main` ran
constexpr std::string_view CRT2{R"(
    extern("ghoti_fake_runtime", "main") const program: fn(): c_int;
    extern("ghoti_fake_runtime", "exit") const exit: fn(code: c_int): noreturn;
    export("mainCRTStartup") const start = fn(): noreturn { exit(program()); };
    export("atexit") const atexit = fn(): c_int { return 0; };
)"};
constexpr std::string_view MINGW32{R"(
    extern("kernel32", "ExitProcess") const ExitProcess: extern fn(
        code: u32,
    ) callconv(.winapi): noreturn;
    let mut ran_main_hook: c_int = 0;
    export("__main") const main_hook = fn(): void { ran_main_hook = 1; };
    export("exit") const exit = fn(code: c_int): noreturn {
        ExitProcess(@bitCast(u32, code + 100 + 10 * ran_main_hook));
    };
)"};
constexpr std::string_view MINGWEX{R"(
    export("__mingw_helper") const helper = fn(): c_int { return 3; };
)"};
// A library gcc built, which calls into the runtime
constexpr std::string_view GCC_LIBRARY{R"(
    extern("ghoti_fake_runtime", "__mingw_helper") const helper: fn(): c_int;
    export("gccish_value") const value = fn(): c_int { return helper() + 2; };
)"};
// A library that calls nothing of the runtime's
constexpr std::string_view PLAIN_LIBRARY{R"(
    export("plain_value") const value = fn(): c_int { return 5; };
)"};

auto emit_object_for(std::string_view             source,
                     const std::filesystem::path& path,
                     std::string_view             triple,
                     bool                         archive) -> void {
    llvm::LLVMContext            context;
    auto                         ctx{helpers::checked_program(source, {}, triple, false)};
    const target::target_options target_opts{.triple_str = std::string{triple}};
    if (archive) {
        REQUIRE(helpers::emit_static_lib(*ctx, context, path, target_opts));
    } else {
        REQUIRE(helpers::emit_object(*ctx, context, path, target_opts));
    }
}

// A fake runtime and two libraries in one folder, as w64devkit keeps raylib beside its runtime
auto write_fake_runtime(const tempdir& dir, std::string_view triple) -> void {
    emit_object_for(CRT2, dir.path / "crt2.o", triple, false);
    emit_object_for(MINGW32, dir.path / "libmingw32.a", triple, true);
    emit_object_for(MINGWEX, dir.path / "libmingwex.a", triple, true);
    emit_object_for(GCC_LIBRARY, dir.path / "libgccish.a", triple, true);
    emit_object_for(PLAIN_LIBRARY, dir.path / "libplain.a", triple, true);
}

auto touch(const std::filesystem::path& path) -> void { std::ofstream{path} << ""; }

} // namespace

TEST_CASE("A C runtime setting reads back as the name it is written with") {
    const auto runtime{GENERATE(from_range(stdx::enum_range<codegen::c_runtime>()))};
    CHECK(codegen::parse_c_runtime(codegen::c_runtime_name(runtime)) == runtime);
    CHECK_FALSE(codegen::parse_c_runtime("glibc"));
}

TEST_CASE("`-l` finds a library's archive the way MinGW's linker does") {
    const tempdir first{"mingw_libs_first"};
    const tempdir second{"mingw_libs_second"};
    touch(first.path / "libfoo.a");
    touch(second.path / "libfoo.dll.a");
    touch(second.path / "bar.lib");
    touch(second.path / "exact-name.a");
    const std::vector dirs{first.path, second.path};

    // The first folder wins over a likelier name in a later one
    CHECK(UNWRAP(codegen::find_library_archive("foo", dirs)) == first.path / "libfoo.a");
    CHECK(UNWRAP(codegen::find_library_archive("bar", dirs)) == second.path / "bar.lib");
    CHECK(UNWRAP(codegen::find_library_archive(":exact-name.a", dirs)) ==
          second.path / "exact-name.a");
    CHECK_FALSE(codegen::find_library_archive("missing", dirs));

    // Within one folder an import library comes ahead of a static one
    touch(first.path / "libfoo.dll.a");
    CHECK(UNWRAP(codegen::find_library_archive("foo", dirs)) == first.path / "libfoo.dll.a");
}

TEST_CASE("A MinGW lib directory is one for the machine its startup object was built for") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    tempdir                     dir{"mingw_runtime_machine"};
    write_fake_runtime(dir, X86_64);

    CHECK(codegen::is_mingw_runtime_dir(dir.path, llvm::Triple{"x86_64-w64-windows-gnu"}));
    CHECK_FALSE(codegen::is_mingw_runtime_dir(dir.path, llvm::Triple{"i686-w64-windows-gnu"}));

    const auto found{
        UNWRAP(codegen::mingw_runtime_in(dir.path, llvm::Triple{std::string{X86_64}}))};
    CHECK(found.dir == dir.path);
    CHECK(found.startup_object(false) == dir.path / "crt2.o");
    CHECK(found.startup_object(true) == dir.path / "dllcrt2.o");
    // Only what the folder has is linked
    CHECK(found.archives() == std::vector{dir.path / "libmingw32.a", dir.path / "libmingwex.a"});

    SECTION("A folder missing one of its parts is not one, though libmingwex.a can be folded in") {
        std::filesystem::remove(dir.path / "libmingwex.a");
        CHECK(codegen::is_mingw_runtime_dir(dir.path, llvm::Triple{"x86_64-w64-windows-gnu"}));
        std::filesystem::remove(dir.path / "libmingw32.a");
        CHECK_FALSE(
            codegen::is_mingw_runtime_dir(dir.path, llvm::Triple{"x86_64-w64-windows-gnu"}));
    }
    SECTION("A ucrt toolchain's C library is ucrt") {
        touch(dir.path / "libucrt.a");
        CHECK(UNWRAP(codegen::mingw_runtime_in(dir.path, llvm::Triple{std::string{X86_64}}))
                  .c_library == "ucrt");
    }
}

TEST_CASE("The runtime ghoti ships is found for every Windows architecture") {
    // The build points GHOTI_MINGW_RUNTIME at the runtimes it builds
    const auto triple{GENERATE(as<std::string_view>{},
                               "x86_64-w64-windows-gnu",
                               "i686-w64-windows-gnu",
                               "aarch64-w64-windows-gnu")};
    CAPTURE(triple);
    const auto runtime{UNWRAP(codegen::shipped_mingw_runtime(llvm::Triple{std::string{triple}}))};
    CHECK(runtime.c_library == "ucrt");
    const auto archives{runtime.archives()};
    CHECK(std::ranges::contains(archives, runtime.dir / "libmingw32.a"));
    CHECK(std::ranges::contains(archives, runtime.dir / "libucrt.a"));
    CHECK(std::ranges::contains(archives, runtime.dir / "libkernel32.a"));
    CHECK(std::filesystem::is_regular_file(runtime.startup_object(true)));
}

TEST_CASE("Only an archive calling into the runtime needs it") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"mingw_runtime_need"};
    write_fake_runtime(dir, X86_64);
    const std::vector dirs{dir.path};
    const auto        runtime{
        UNWRAP(codegen::mingw_runtime_in(dir.path, llvm::Triple{std::string{X86_64}}))};

    SECTION("Named with -l") {
        const std::vector<std::string> gcc{"gccish"};
        const auto need{UNWRAP(codegen::find_runtime_need(runtime, {}, gcc, dirs))};
        CHECK(need.archive == dir.path / "libgccish.a");
        CHECK(need.symbol == "__mingw_helper");
    }
    SECTION("Given as an input") {
        const std::vector inputs{dir.path / "libgccish.a"};
        CHECK(codegen::find_runtime_need(runtime, inputs, {}, {}));
    }
    SECTION("A library that calls nothing of it, or one that isn't there") {
        const std::vector<std::string> plain{"plain", "kernel32", "missing"};
        CHECK_FALSE(codegen::find_runtime_need(runtime, {}, plain, dirs));
    }
}

TEST_CASE("A MinGW runtime asked for that isn't one, or off windows-gnu, is an error") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    llvm::LLVMContext           context;
    const tempdir               empty{"mingw_runtime_none"};
    const tempfile              exe{"test_mingw_runtime_missing"};

    // A named folder is an error under `detect` too, since naming it says to use it
    const auto [triple, runtime, expected]{
        GENERATE(table<std::string_view, codegen::c_runtime, std::string_view>({
            {"x86_64-pc-windows-msvc", codegen::c_runtime::MINGW, "links only for a windows-gnu"},
            {"x86_64-unknown-linux-gnu", codegen::c_runtime::MINGW, "links only for a windows-gnu"},
            {X86_64, codegen::c_runtime::MINGW, "is not a MinGW lib directory for"},
            {X86_64, codegen::c_runtime::DETECT, "is not a MinGW lib directory for"},
        }))};
    auto ctx{
        helpers::checked_program("pub const main = fn(): u8 { return 0; };", {}, triple, false)};
    codegen::extra_linker_options linker_opts{helpers::default_linker_options()};
    linker_opts.runtime   = runtime;
    linker_opts.mingw_dir = empty.path;
    const auto linked{helpers::emit_executable(
        *ctx, context, exe, {.triple_str = std::string{triple}}, {}, linker_opts)};
    REQUIRE_FALSE(linked);
    CHECK(UNWRAP(linked.error().get_message()).contains(expected));
}

#if GHOTI_WINDOWS
TEST_CASE("A program linking a library that calls into the MinGW runtime starts in the runtime") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"mingw_runtime_link"};
    write_fake_runtime(dir, X86_64);

    // Each library is named only by the program that calls it, as only a named one is looked at
    constexpr std::string_view program{R"(
        extern("{0}", "{0}_value") const value: fn(): c_int;
        pub const main = fn(): u8 {{ return @intCast(u8, value()); }};
    )"};
    const auto runtime{GENERATE(codegen::c_runtime::DETECT, codegen::c_runtime::MINGW)};
    const auto use_gcc{GENERATE(true, false)};
    CAPTURE(codegen::c_runtime_name(runtime), use_gcc);

    llvm::LLVMContext context;
    const auto        source{fmt::format(program, use_gcc ? "gccish" : "plain")};
    auto              ctx{helpers::checked_program(source, {}, X86_64, false)};
    const tempfile exe{std::in_place,
                       fmt::format("{}.exe", tempfile::make_temp_path("test_mingw_link").string())};
    codegen::extra_linker_options linker_opts{helpers::default_linker_options()};
    std::vector                   dirs{dir.path};
    linker_opts.library_paths = dirs;
    linker_opts.runtime       = runtime;
    linker_opts.mingw_dir     = dir.path;
    REQUIRE(helpers::emit_executable(
        *ctx, context, exe.path, {.triple_str = std::string{X86_64}}, {}, linker_opts));
    const auto code{helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()})))};

    // The runtime's `__main` replaced ghoti's stub, and its `exit` ended the program
    if (use_gcc || runtime == codegen::c_runtime::MINGW) {
        CHECK(code == 115);
    } else {
        // Nothing needed the runtime, so the program started and ended as it does without one
        CHECK(code == 5);
    }
}

TEST_CASE("A library that calls into the MinGW runtime fails to link without it, with a hint") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"mingw_runtime_off"};
    write_fake_runtime(dir, X86_64);

    constexpr std::string_view program{R"(
        extern("gccish", "gccish_value") const gccish: fn(): c_int;
        pub const main = fn(): u8 { return @intCast(u8, gccish()); };
    )"};
    llvm::LLVMContext          context;
    auto                       ctx{helpers::checked_program(program, {}, X86_64, false)};
    const tempfile             exe{"test_mingw_runtime_off"};
    // The runtime is in a search folder but not named, and a search folder is never taken for one
    codegen::extra_linker_options linker_opts{helpers::default_linker_options()};
    std::vector                   dirs{dir.path};
    linker_opts.library_paths = dirs;
    const auto linked{helpers::emit_executable(
        *ctx, context, exe, {.triple_str = std::string{X86_64}}, {}, linker_opts)};
    REQUIRE_FALSE(linked);
    const auto message{UNWRAP(linked.error().get_message())};
    CHECK(message.contains("__mingw_helper"));
    CHECK(message.contains("hint: these come from the MinGW C runtime"));
}
#endif

} // namespace ghoti::tests
