#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/harness/hooks.hh>
#include <stdx/option.hh>

#include "compiler/codegen/elf_dynamic.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/llvm_scope.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"
#include "compiler/target/triple.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr auto shared_library = R"(
    export("ghoti_shared_probe") const probe = fn(): i32 { return 7; };
)";

constexpr auto shared_user = R"(
    extern("c", "ghoti_shared_probe") const probe: fn(): i32;
    pub const main = fn(): i32 {
        return probe();
    };
)";

} // namespace

TEST_CASE("An ELF library name resolves where lld's search finds it") {
    tempdir first{"elf_search_first"};
    tempdir second{"elf_search_second"};
    first.write("libboth.a", "");
    first.write("libboth.so", "");
    first.write("libstatic.a", "");
    second.write("libstatic.so", "");
    second.write("exact.so.6", "");
    const std::vector dirs{first.path, second.path};

    SECTION("a shared object over an archive in one folder") {
        CHECK(codegen::find_elf_library("both", dirs) == first.path / "libboth.so");
    }

    SECTION("the first folder holding either") {
        CHECK(codegen::find_elf_library("static", dirs) == first.path / "libstatic.a");
    }

    SECTION("a file `-l:` names itself") {
        CHECK(codegen::find_elf_library(":exact.so.6", dirs) == second.path / "exact.so.6");
    }

    SECTION("nothing by that name") { CHECK_FALSE(codegen::find_elf_library("missing", dirs)); }
}

TEST_CASE("A target's standard dynamic linker is where its C library installs it") {
    const auto [triple_str, expected]{GENERATE(table<std::string_view, std::string_view>({
        {"x86_64-unknown-linux-gnu", "/lib64/ld-linux-x86-64.so.2"},
        {"aarch64-unknown-linux-gnu", "/lib/ld-linux-aarch64.so.1"},
        {"riscv64-unknown-linux-gnu", "/lib/ld-linux-riscv64-lp64d.so.1"},
        {"arm-unknown-linux-gnueabihf", "/lib/ld-linux-armhf.so.3"},
        {"i686-unknown-linux-gnu", "/lib/ld-linux.so.2"},
        {"x86_64-unknown-linux-musl", "/lib/ld-musl-x86_64.so.1"},
        {"aarch64-unknown-linux-musl", "/lib/ld-musl-aarch64.so.1"},
    }))};
    const llvm::Triple triple{target::resolve_target_triple(triple_str)};
    // This machine names its own, which `/usr/bin/env` may keep elsewhere
    if (codegen::is_native_target(triple)) { return; }
    CHECK(codegen::dynamic_linker(triple) == std::string{expected});
}

TEST_CASE("An executable that links a shared object names the dynamic linker that loads it") {
    codegen::llvm_scope   scope;
    stdx::untracked_scope untracked_guard;

    const auto                    triple_str{GENERATE(as<std::string_view>{},
                                                      "x86_64-unknown-linux-gnu",
                                                      "aarch64-unknown-linux-gnu",
                                                      "x86_64-unknown-linux-musl")};
    const target::target_options  target_opts{.triple_str = std::string{triple_str}};
    const llvm::Triple            triple{target::resolve_target_triple(triple_str)};

    llvm::LLVMContext context;
    tempdir           dir{"elf_shared_probe"};
    {
        auto ctx{helpers::checked_program(shared_library, {}, triple_str)};
        REQUIRE(helpers::emit_dynamic_lib(*ctx, context, dir.path / "libprobe.so", target_opts));
    }

    tempfile exe{"elf_shared_user"};
    auto     linker_opts{helpers::default_linker_options()};

    SECTION("with a shared object") {
        std::vector<std::filesystem::path> search{dir.path};
        std::vector<std::string>           libraries{"probe"};
        linker_opts.library_paths = search;
        linker_opts.libraries     = libraries;
        auto ctx{helpers::checked_program(shared_user, {}, triple_str)};
        REQUIRE(helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts));

        const auto interpreter{codegen::read_program_interpreter(exe, triple)};
        REQUIRE(interpreter);
        CHECK(interpreter == codegen::dynamic_linker(triple));
        // Before the interpreter was named the program crashed on its first call into the library
        if (codegen::is_native_target(triple)) {
            CHECK(helpers::portable_exit_code(UNWRAP(spawn_child(mock_argv{exe.path.string()}))) ==
                  7);
        }
    }

    SECTION("without one") {
        auto ctx{helpers::checked_program(
            R"(pub const main = fn(): i32 { return 0; };)", {}, triple_str)};
        REQUIRE(helpers::emit_executable(*ctx, context, exe, target_opts, {}, linker_opts));
        CHECK_FALSE(codegen::read_program_interpreter(exe, triple));
    }
}

} // namespace ghoti::tests
