#include <filesystem>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>

#include "codegen/error.hh"
#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/bin_utils.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"
#include "target/options.hh"
#include "target/triple.hh"

namespace ghoti::tests {

TEST_CASE("Every common triple is one the compiler builds an object for") {
    const codegen::llvm_scope scope;
    for (const auto triple : target::common_triples()) {
        INFO(triple);
        CHECK_FALSE(codegen::unsupported_target(triple).has_value());

        auto              ctx{helpers::checked_program(R"(
            export const add = fn(a: i32, b: i32): i32 { return a +% b; };
        )",
                                                       {},
                                                       triple)};
        const tempfile    object{"common_triple.o"};
        llvm::LLVMContext context;
        REQUIRE(
            helpers::emit_object(*ctx, context, object, {.triple_str = std::string{triple}}, {}));
        CHECK(std::filesystem::file_size(object.path) > 0);
    }
}

TEST_CASE("A triple naming something nothing knows is refused with the closest name") {
    const auto problem{
        [](std::string_view triple) { return codegen::unsupported_target(triple).value_or(""); }};

    CHECK(problem("x86_64-unknown-linux-gnu").empty());
    CHECK(problem("x86_64-linux").empty());
    CHECK(problem("riscv64-unknown-elf").empty());
    CHECK(problem("thumbv7em-none-eabihf").empty());
    CHECK(problem("aarch64-apple-macosx14.0").empty());
    CHECK(problem("x86_64-unknown-unknown").empty());
    CHECK(problem("armv7-unknown-linux-android24").empty());

    CHECK(problem("x86_46-unknown-linux-gnu") ==
          "unknown architecture 'x86_46' in target 'x86_46-unknown-linux-gnu'; did you mean "
          "'x86_64'?");
    CHECK(problem("bogus-unknown-linux") ==
          "unknown architecture 'bogus' in target 'bogus-unknown-linux'");
    CHECK(problem("x86_64-unknown-linx-gnu") ==
          "unknown operating system 'linx' in target 'x86_64-unknown-linx-gnu'; did you mean "
          "'linux'?");
    CHECK(problem("aarch64-linx-gnu") ==
          "unknown operating system 'linx' in target 'aarch64-linx-gnu'; did you mean 'linux'?");
    CHECK(problem("x86_64-acme-linux-gnu").empty());
    CHECK(problem("x86_64-acme").empty());
    CHECK(problem("x86_64-unknown-banana") ==
          "unknown operating system 'banana' in target 'x86_64-unknown-banana'");
    CHECK(problem("x86_64-unknown-linux-gun") ==
          "unknown ABI 'gun' in target 'x86_64-unknown-linux-gun'; did you mean 'gnu'?");
    CHECK(problem("mips-unknown-linux-gnu") ==
          "this compiler has no 'mips' backend, which target 'mips-unknown-linux-gnu' needs");
}

TEST_CASE("Target initialization and triple resolution") {
    const codegen::llvm_scope scope;

    SECTION("Default triple resolves to host") {
        const auto default_triple{target::resolve_target_triple()};
        CHECK_FALSE(default_triple.empty());
    }

    SECTION("Explicit triples are normalized") {
        const auto  linux_triple{target::resolve_target_triple("x86_64-unknown-linux-gnu")};
        const auto& linux_triple_str{linux_triple.str()};
        CHECK(linux_triple_str.contains("x86_64"));
        CHECK(linux_triple_str.contains("linux"));

        const auto arm_triple{target::resolve_target_triple("aarch64-unknown-linux-gnu")};
        const auto arm_triple_str{arm_triple.str()};
        CHECK(arm_triple_str.contains("aarch64"));
    }

    SECTION("Windows triples default to GNU unless MSVC is explicitly requested") {
        const auto win_plain{target::resolve_target_triple("x86_64-windows")};
        CHECK(win_plain.isOSWindows());
        CHECK(win_plain.isGNUEnvironment());

        const auto win_gnu{target::resolve_target_triple("x86_64-w64-windows-gnu")};
        CHECK(win_gnu.isOSWindows());
        CHECK(win_gnu.isGNUEnvironment());

        const auto win_msvc{target::resolve_target_triple("x86_64-pc-windows-msvc")};
        CHECK(win_msvc.isOSWindows());
        CHECK(win_msvc.getEnvironment() == llvm::Triple::MSVC);
    }
}

TEST_CASE("Target machine creation across architectures") {
    const codegen::llvm_scope scope;

    SECTION("Host target machine creation") {
        const target::target_options opts;
        REQUIRE(UNWRAP(codegen::create_target_machine(opts)));
    }

    SECTION("Cross-target machine creation for enabled targets") {
        const std::string triple{GENERATE("x86_64-unknown-linux-gnu",
                                          "x86_64-w64-windows-gnu",
                                          "aarch64-unknown-linux-gnu",
                                          "armv7-unknown-linux-gnueabihf",
                                          "riscv64-unknown-linux-gnu",
                                          "wasm32-unknown-unknown")};

        const target::target_options opts{.triple_str = triple};
        auto                         tm{UNWRAP(codegen::create_target_machine(opts))};
        CHECK(tm->getTargetTriple().str().contains(stdx::string::substr(triple, 0, 4)));
    }

    SECTION("Invalid target triple returns error") {
        const target::target_options opts{.triple_str = "invalid-unknown-target-triple"};
        CHECK(UNWRAP_ERR(codegen::create_target_machine(opts)).get_error() ==
              codegen::error::TARGET_LOOKUP_FAILED);
    }
}

TEST_CASE("CodeGen OptLevel translation") {
    using target::opt_level;

    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::O0) == llvm::CodeGenOptLevel::None);
    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::O1) == llvm::CodeGenOptLevel::Less);
    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::O2) == llvm::CodeGenOptLevel::Default);
    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::O3) == llvm::CodeGenOptLevel::Aggressive);
    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::Os) == llvm::CodeGenOptLevel::Default);
    CHECK(codegen::to_llvm_codegen_opt_level(opt_level::Oz) == llvm::CodeGenOptLevel::Default);
}

TEST_CASE("Object file emission") {
    constexpr auto input = R"(
        pub const add = fn(a: i64, b: i64): i64 {
            return a + b;
        };

        pub const multiply = fn(a: i64, b: i64): i64 {
            return a * b;
        };
    )";

    SECTION("Emit host object file") {
        const codegen::llvm_scope scope;
        llvm::LLVMContext         context;
        auto                      ctx{helpers::checked_program(input)};

        const tempfile                   f{"test_output_host.o"};
        const target::target_options     target_opts{.level = target::opt_level::O2};
        const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};

        REQUIRE(helpers::emit_object(*ctx, context, f, target_opts, opt_opts));
        CHECK(path_utils::exists(f));
        CHECK(std::filesystem::file_size(f) > 0);
    }

    SECTION("Emit cross-target object file for Linux x86_64") {
        const codegen::llvm_scope scope;
        llvm::LLVMContext         context;
        auto                      ctx{helpers::checked_program(input)};

        const tempfile               f{"test_output_linux_x86_64.o"};
        const target::target_options target_opts{
            .triple_str = "x86_64-unknown-linux-gnu",
            .level      = target::opt_level::O2,
        };

        REQUIRE(helpers::emit_object(*ctx, context, f, target_opts));
        CHECK(path_utils::exists(f));
        CHECK(std::filesystem::file_size(f) > 0);
        CHECK(bin_utils::check_elf_header(f));
    }

    SECTION("Emit cross-target object file for Windows x86_64 MinGW") {
        const codegen::llvm_scope scope;
        llvm::LLVMContext         context;
        auto                      ctx{helpers::checked_program(input)};

        const tempfile               f{"test_output_windows_x86_64.o"};
        const target::target_options target_opts{
            .triple_str = "x86_64-w64-windows-gnu",
            .level      = target::opt_level::O1,
        };

        REQUIRE(helpers::emit_object(*ctx, context, f, target_opts));
        CHECK(path_utils::exists(f));
        CHECK(std::filesystem::file_size(f) > 0);
    }
}

} // namespace ghoti::tests
