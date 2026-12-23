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
        CHECK_FALSE(choice.names_library);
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
    write_shared(dir, "libc.so");
    write_shared(dir, "libuser.so", {"c"});

    llvm::LLVMContext        context;
    const tempfile           exe{"c_library_surprise_exe"};
    auto                     linker_opts{helpers::default_linker_options()};
    std::vector              dirs{dir.path};
    std::vector<std::string> libraries{"user"};
    linker_opts.library_paths = dirs;
    linker_opts.libraries     = libraries;
    const target::target_options target_opts{.triple_str = std::string{LINUX}};
    const auto                   link{[&] {
        auto ctx{helpers::checked_program(
            R"(pub const main = fn(): i32 { return 0; };)", {}, LINUX, false)};
        return helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts);
    }};

    SECTION("compiled without it") {
        linker_opts.link_libc = false;
        const auto linked{link()};
        REQUIRE_FALSE(linked);
        const auto message{UNWRAP(linked.error().get_message())};
        CHECK(message.contains("libuser.so loads 'libc.so'"));
        CHECK(message.contains("--c-runtime libc"));
    }

    SECTION("compiled with it, or by a build that never asked") {
        linker_opts.link_libc = GENERATE(stdx::option<bool>{true}, stdx::option<bool>{});
        CHECK(link());
    }

    SECTION("told to go without") {
        linker_opts.link_libc = false;
        linker_opts.runtime   = codegen::c_runtime::NONE;
        CHECK(link());
    }
}

} // namespace ghoti::tests
