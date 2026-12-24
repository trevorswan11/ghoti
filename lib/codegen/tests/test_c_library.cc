#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/harness/hooks.hh>
#include <stdx/option.hh>

#include "codegen/c_library.hh"
#include "codegen/elf_dynamic.hh"
#include "codegen/linker.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/mingw_runtime.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view LINUX{"x86_64-unknown-linux-gnu"};

constexpr std::string_view LIBRARY{R"(
    export("ghoti_probe") const probe = fn(): i32 { return 7; };
)"};
// Calls one routine only a C library has, one compiler_rt has, and one nothing here has
constexpr std::string_view CALLS_PUTS{R"(
    extern("c", "puts") const puts: fn(text: [:0]u8): c_int;
    export("say") const say = fn(): c_int { return puts("hi"); };
)"};
constexpr std::string_view CALLS_MEMCPY{R"(
    extern("c", "memcpy") const memcpy: fn(to: ^mut u8, from: ^u8, len: usize): ^mut u8;
    export("copy") const copy = fn(to: ^mut u8, from: ^u8): ^mut u8 { return memcpy(to, from, 4); };
)"};
constexpr std::string_view CALLS_OWN{R"(
    extern("c", "ghoti_own_helper") const helper: fn(): c_int;
    export("ask") const ask = fn(): c_int { return helper(); };
)"};
constexpr std::string_view DEFINES_PUTS{R"(
    export("puts") const puts = fn(text: [:0]u8): c_int { _ = text; return 0; };
)"};

[[nodiscard]] auto linux_triple() -> llvm::Triple {
    return llvm::Triple{target::resolve_target_triple(LINUX)};
}

auto write_object(std::string_view source, const std::filesystem::path& path) -> void {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(source, {}, LINUX, false)};
    REQUIRE(helpers::emit_object(*ctx, context, path, {.triple_str = std::string{LINUX}}));
}

// A shared object in `dir` that loads each of `libraries` from it
auto write_shared(const tempdir&           dir,
                  std::string_view         name,
                  std::vector<std::string> libraries = {}) -> void {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(LIBRARY, {}, LINUX, false)};
    auto              linker_opts{helpers::default_linker_options()};
    std::vector       dirs{dir.path};
    linker_opts.library_paths = dirs;
    linker_opts.libraries     = libraries;
    REQUIRE(helpers::emit_dynamic_lib(
        *ctx, context, dir.path / name, {.triple_str = std::string{LINUX}}, {}, linker_opts));
}

// A stand-in C library's start objects: `_start` calls the program's `main` and never returns
constexpr std::string_view FAKE_START{R"(
    extern("c", "main") const program: fn(argc: c_int, argv: ^^u8, envp: ^^u8): c_int;
    export("_start") const start = fn(): noreturn {
        _ = program(0, nullptr, nullptr);
        while (true) {}
    };
)"};
constexpr std::string_view FAKE_INIT{R"(export("_init") const init = fn(): void {};)"};
constexpr std::string_view FAKE_FINI{R"(export("_fini") const fini = fn(): void {};)"};

auto write_fake_c_library(const tempdir& dir) -> void {
    write_object(FAKE_START, dir.path / "crt1.o");
    write_object(FAKE_INIT, dir.path / "crti.o");
    write_object(FAKE_FINI, dir.path / "crtn.o");
    write_shared(dir, "libc.so");
}

[[nodiscard]] auto chosen(const codegen::extra_linker_options& opts) -> codegen::c_library_choice {
    return UNWRAP(codegen::choose_c_library(linux_triple(), opts));
}

} // namespace

TEST_CASE("A C library is known by the name it installs itself as") {
    const auto [name, expected]{GENERATE(table<std::string_view, bool>({
        {"libc.so.6", true},
        {"libc.so", true},
        {"libc.musl-x86_64.so.1", true},
        {"libc.a", true},
        {"libcurl.so.4", false},
        {"libc++.so.1", false},
        {"libm.so.6", false},
    }))};
    CAPTURE(name);
    CHECK(codegen::is_c_library_name(name) == expected);
}

TEST_CASE("A target with no inputs links its C library only where the target or the flag says") {
    const auto [triple_str, runtime, linked]{
        GENERATE(table<std::string_view, codegen::c_runtime, bool>({
            {"x86_64-unknown-linux-gnu", codegen::c_runtime::DETECT, false},
            {"x86_64-unknown-linux-gnu", codegen::c_runtime::NONE, false},
            {"x86_64-unknown-linux-gnu", codegen::c_runtime::LIBC, true},
            {"aarch64-unknown-linux-musl", codegen::c_runtime::LIBC, true},
            {"aarch64-apple-macosx", codegen::c_runtime::DETECT, true},
            {"aarch64-apple-macosx", codegen::c_runtime::NONE, true},
            {"x86_64-pc-windows-msvc", codegen::c_runtime::DETECT, false},
            {"x86_64-pc-windows-msvc", codegen::c_runtime::LIBC, true},
            {"wasm32-unknown-unknown", codegen::c_runtime::DETECT, false},
            {"x86_64-unknown-none-elf", codegen::c_runtime::DETECT, false},
        }))};
    CAPTURE(triple_str, codegen::c_runtime_name(runtime));
    const llvm::Triple triple{target::resolve_target_triple(triple_str)};
    const auto         choice{UNWRAP(codegen::choose_c_library(triple, {.runtime = runtime}))};
    CHECK(choice.linked == linked);
    // Only an ELF link has to name a library nothing among its inputs holds
    CHECK(choice.names_library == (linked && triple.isOSLinux()));
}

TEST_CASE("Asking for a C library on a target that has none is an error") {
    const auto         triple_str{GENERATE(as<std::string_view>{},
                                           "wasm32-unknown-unknown",
                                           "x86_64-unknown-none-elf",
                                           "x86_64-unknown-uefi")};
    const llvm::Triple triple{target::resolve_target_triple(triple_str)};
    const auto choice{codegen::choose_c_library(triple, {.runtime = codegen::c_runtime::LIBC})};
    REQUIRE_FALSE(choice);
    CHECK(UNWRAP(choice.error().get_message()).contains("links no C library"));
}

TEST_CASE("A library the link names as the C library brings it") {
    const auto               name{GENERATE(as<std::string>{}, "c", ":libc.so.6")};
    std::vector<std::string> libraries{"m", name};
    const auto               choice{chosen({.libraries = libraries})};
    CHECK(choice.linked);
    CHECK_FALSE(choice.names_library);
    CHECK(UNWRAP(choice.reason).contains(name));
}

TEST_CASE("A shared object's needed libraries are read from its dynamic section") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_needed"};
    write_shared(dir, "libc.so");
    write_shared(dir, "libplain.so");
    write_shared(dir, "libuser.so", {"c", "plain"});

    CHECK(codegen::needed_libraries(dir.path / "libplain.so").empty());
    CHECK(codegen::needed_libraries(dir.path / "libuser.so") ==
          std::vector<std::string>{"libc.so", "libplain.so"});
    // Anything that isn't a shared object loads nothing
    dir.write("notes.txt", "libc.so");
    CHECK(codegen::needed_libraries(dir.path / "notes.txt").empty());
}

TEST_CASE("A shared object that loads a C library brings it, however far down") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_shared"};
    write_shared(dir, "libc.so");
    write_shared(dir, "libplain.so");
    write_shared(dir, "libdirect.so", {"c"});
    write_shared(dir, "libmiddle.so", {"direct"});
    write_shared(dir, "libouter.so", {"middle", "plain"});
    std::vector dirs{dir.path};

    SECTION("named with `-l`") {
        const auto [library, linked]{GENERATE(table<std::string, bool>({
            {"plain", false},
            {"direct", true},
            {"middle", true},
            {"outer", true},
        }))};
        CAPTURE(library);
        std::vector<std::string> libraries{library};
        const auto               choice{chosen({.library_paths = dirs, .libraries = libraries})};
        CHECK(choice.linked == linked);
        // The program's own link has to name the library its shared objects only load
        CHECK(choice.names_library == linked);
        if (linked) { CHECK(UNWRAP(choice.reason).contains("loads 'libc.so'")); }
    }

    SECTION("given as an input") {
        std::vector inputs{dir.path / "libouter.so"};
        const auto  choice{chosen({.objects = inputs})};
        CHECK(choice.linked);
        CHECK(UNWRAP(choice.reason).contains("libouter.so"));
    }

    SECTION("the C library itself as an input") {
        std::vector inputs{dir.path / "libc.so"};
        CHECK(UNWRAP(chosen({.objects = inputs}).reason).contains("is a C library"));
    }
}

TEST_CASE("An object brings the C library by calling what only it supplies") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_symbols"};
    write_object(CALLS_PUTS, dir.path / "puts.o");
    write_object(CALLS_MEMCPY, dir.path / "memcpy.o");
    write_object(CALLS_OWN, dir.path / "own.o");
    write_object(DEFINES_PUTS, dir.path / "defines.o");

    SECTION("a C library routine") {
        std::vector inputs{dir.path / "own.o", dir.path / "puts.o"};
        const auto  choice{chosen({.objects = inputs})};
        CHECK(choice.linked);
        CHECK(choice.names_library);
        CHECK(UNWRAP(choice.reason).contains("puts.o"));
        CHECK(UNWRAP(choice.reason).contains("'puts'"));
    }

    SECTION("a routine compiler_rt supplies, or the program does") {
        std::vector inputs{dir.path / "memcpy.o", dir.path / "own.o"};
        CHECK_FALSE(chosen({.objects = inputs}).linked);
    }

    SECTION("a routine another input defines") {
        std::vector inputs{dir.path / "puts.o", dir.path / "defines.o"};
        CHECK_FALSE(chosen({.objects = inputs}).linked);
    }

    SECTION("set aside when no C runtime is asked for") {
        std::vector inputs{dir.path / "puts.o"};
        const auto  choice{chosen({.objects = inputs, .runtime = codegen::c_runtime::NONE})};
        CHECK_FALSE(choice.linked);
        CHECK(UNWRAP(choice.reason).contains("'puts'"));
    }
}

TEST_CASE("A link can't bring a C library its code was compiled without") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_surprise"};
    write_fake_c_library(dir);
    write_shared(dir, "libuser.so", {"c"});

    llvm::LLVMContext        context;
    const tempfile           exe{"c_library_surprise_exe"};
    auto                     linker_opts{helpers::default_linker_options()};
    std::vector              dirs{dir.path};
    std::vector<std::string> libraries{"user"};
    linker_opts.library_paths = dirs;
    linker_opts.libraries     = libraries;
    const target::target_options target_opts{.triple_str = std::string{LINUX}};
    const auto                   link{[&](bool compiled_with) {
        auto ctx{helpers::checked_program(
            R"(pub const main = fn(): i32 { return 0; };)", {}, LINUX, false)};
        ctx->sema_ctx.link_libc = compiled_with;
        linker_opts.link_libc   = compiled_with;
        return helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts);
    }};

    SECTION("compiled without it") {
        const auto linked{link(false)};
        REQUIRE_FALSE(linked);
        const auto message{UNWRAP(linked.error().get_message())};
        CHECK(message.contains("libuser.so loads 'libc.so'"));
        CHECK(message.contains("--c-runtime libc"));
    }

    SECTION("compiled with it") { CHECK(link(true)); }

    SECTION("told to go without") {
        linker_opts.runtime = codegen::c_runtime::NONE;
        CHECK(link(false));
    }
}

TEST_CASE("A folder is a C library's when it holds the library and its start objects") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_folder"};
    write_fake_c_library(dir);
    const auto triple{linux_triple()};

    SECTION("with a shared library") {
        const auto found{UNWRAP(codegen::elf_c_library_in(dir.path, triple))};
        CHECK(found.shared);
        CHECK(found.start_objects() == std::vector{dir.path / "crt1.o", dir.path / "crti.o"});
        CHECK(found.end_object() == dir.path / "crtn.o");
    }

    SECTION("with only an archive") {
        std::filesystem::rename(dir.path / "libc.so", dir.path / "libc.a");
        CHECK_FALSE(UNWRAP(codegen::elf_c_library_in(dir.path, triple)).shared);
    }

    SECTION("not without each start object, or the library") {
        const auto missing{
            GENERATE(as<std::string_view>{}, "crt1.o", "crti.o", "crtn.o", "libc.so")};
        CAPTURE(missing);
        std::filesystem::remove(dir.path / missing);
        CHECK_FALSE(codegen::elf_c_library_in(dir.path, triple));
    }

    SECTION("not for another machine") {
        const llvm::Triple other{target::resolve_target_triple("aarch64-unknown-linux-gnu")};
        CHECK_FALSE(codegen::elf_c_library_in(dir.path, other));
    }
}

TEST_CASE("A Linux link takes its C library from the folder it is told, then from `-L`") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_found"};
    const tempdir               empty{"c_library_empty"};
    write_fake_c_library(dir);
    const auto triple{linux_triple()};

    SECTION("the named folder") {
        const auto found{UNWRAP(codegen::find_elf_c_library(triple, {.libc_dir = dir.path}))};
        CHECK(found.dir == dir.path);
    }

    SECTION("a named folder that isn't one") {
        const auto found{codegen::find_elf_c_library(triple, {.libc_dir = empty.path})};
        REQUIRE_FALSE(found);
        CHECK(UNWRAP(found.error().get_message()).contains("is not a C library folder"));
    }

    SECTION("a search folder") {
        std::vector dirs{empty.path, dir.path};
        CHECK(UNWRAP(codegen::find_elf_c_library(triple, {.library_paths = dirs})).dir == dir.path);
    }

    SECTION("nowhere, on a machine that isn't the target") {
        if (codegen::is_native_target(triple)) { return; }
        const auto found{codegen::find_elf_c_library(triple, {})};
        REQUIRE_FALSE(found);
        CHECK(UNWRAP(found.error().get_message()).contains("--libc-dir"));
    }
}

TEST_CASE("A Linux program that links a C library starts in the library's start object") {
    const codegen::llvm_scope   scope;
    const stdx::untracked_scope untracked_guard;
    const tempdir               dir{"c_library_start"};
    write_fake_c_library(dir);
    const auto triple{linux_triple()};

    llvm::LLVMContext            context;
    const tempfile               exe{"c_library_start_exe"};
    const target::target_options target_opts{.triple_str = std::string{LINUX}};
    auto                         linker_opts{helpers::default_linker_options()};
    linker_opts.runtime  = codegen::c_runtime::LIBC;
    linker_opts.libc_dir = dir.path;
    constexpr std::string_view program{R"(
        threadlocal let mut counter: u64 = 41;
        pub const main = fn(): i32 { counter += 1; return 0; };
    )"};

    SECTION("compiled for one") {
        auto ctx{helpers::checked_program(program, {}, LINUX, false)};
        ctx->sema_ctx.link_libc = true;
        linker_opts.link_libc   = true;
        const auto linked{
            helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts)};
        if (!linked) { FAIL(UNWRAP(linked.error().get_message())); }
        // The library's loader runs the program, which loads the library
        CHECK(codegen::read_program_interpreter(exe, triple) == codegen::dynamic_linker(triple));
        CHECK(codegen::needed_libraries(exe) == std::vector<std::string>{"libc.so"});
    }

    SECTION("compiled for none, whose own `_start` the start object's collides with") {
        auto       ctx{helpers::checked_program(program, {}, LINUX, false)};
        const auto linked{
            helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts)};
        REQUIRE_FALSE(linked);
        CHECK(UNWRAP(linked.error().get_message()).contains("'main'"));
    }
}

} // namespace ghoti::tests
