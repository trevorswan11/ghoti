#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>

#include "compiler/codegen/backend.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/verifier.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Valueless extern global lowers as a declaration") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        extern let mut errno_val: i32;
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    auto& gv{UNWRAP(llvm_mod->getGlobalVariable("errno_val"))};
    CHECK(gv.isDeclaration());
    CHECK_FALSE(gv.hasInitializer());
    CHECK(gv.getLinkage() == llvm::GlobalValue::ExternalLinkage);
}

TEST_CASE("Same extern global from root and imported module does not collide") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(
        R"(
            import "libc.gh" as libc;
            extern let mut errno_val: i32;
            pub const main = fn(args: [][:0]u8): void {};
        )",
        {helpers::mock_file{"libc.gh", "pub extern let mut errno_val: i32;", "libc"}})};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    auto& gv{UNWRAP(llvm_mod->getGlobalVariable("errno_val"))};
    CHECK(gv.isDeclaration());
    CHECK_FALSE(gv.hasInitializer());
}

TEST_CASE("An extern global another module exports lowers as that definition") {
    llvm::LLVMContext context;

    // `std.os.linux` declares `__ghoti_environ`, which `std/start.gh` defines
    const auto [root, imported]{GENERATE(table<std::string_view, std::string_view>({
        {R"(
            import "env.gh" as env;
            export let mut shared: i32 = 7;
            pub const peek = fn(): i32 { return env.read(); };
            pub const main = fn(args: [][:0]u8): void { _ = peek(); };
        )",
         "extern let shared: i32; pub const read = fn(): i32 { return shared; };"},
        {R"(
            import "env.gh" as env;
            extern let shared: i32;
            pub const peek = fn(): i32 { return shared + env.read(); };
            pub const main = fn(args: [][:0]u8): void { _ = peek(); };
        )",
         "export let mut shared: i32 = 7; pub const read = fn(): i32 { return shared; };"},
    }))};
    auto ctx{helpers::checked_program(root, {helpers::mock_file{"env.gh", imported, "env"}})};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));
    CHECK(gir::verify(*UNWRAP(ctx->program)->out->gir).empty());

    auto& gv{UNWRAP(llvm_mod->getGlobalVariable("shared"))};
    CHECK_FALSE(gv.isDeclaration());
    CHECK(gv.hasInitializer());
}

TEST_CASE("Global with an initializer stays a definition") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const answer: i32 = 42;
        pub const main = fn(args: [][:0]u8): void {};
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod));

    auto& gv{UNWRAP(llvm_mod->getGlobalVariable("answer"))};
    CHECK(gv.hasInitializer());
    CHECK_FALSE(gv.isDeclaration());
}

} // namespace ghoti::tests
