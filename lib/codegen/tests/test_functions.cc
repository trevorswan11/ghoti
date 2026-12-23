#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>

#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("LLVM lowering full GIR") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const max = fn(a: i32, b: i32): i32 {
            if (a > b) {
                return a;
            } else {
                return b;
            };
        };

        pub const test_call = fn(): i32 {
            return max(10, 20);
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};

    const bool broken{llvm::verifyModule(*llvm_mod)};
    CHECK_FALSE(broken);

    auto* lowered_max{llvm_mod->getFunction("max")};
    REQUIRE(lowered_max != nullptr);

    auto* lowered_caller{llvm_mod->getFunction("test_call")};
    REQUIRE(lowered_caller != nullptr);
}

TEST_CASE("LLVM lowering globals and initializers from source") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        const GLOBAL_CONST: i32 = 100;
        let mut global_var: i64 = 500;
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};

    CHECK_FALSE(llvm::verifyModule(*llvm_mod));
    CHECK(UNWRAP(llvm_mod->getGlobalVariable("GLOBAL_CONST", true)).isConstant());
    CHECK_FALSE(UNWRAP(llvm_mod->getGlobalVariable("global_var", true)).isConstant());
}

TEST_CASE("LLVM lowering loops and mutation") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const sum_to = fn(n: i32): i32 {
            let mut sum: i32 = 0;
            let mut i: i32 = 1;
            while (i <= n) {
                sum = sum + i;
                i = i + 1;
            };
            return sum;
        };
    )")};

    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};

    CHECK_FALSE(llvm::verifyModule(*llvm_mod));
    CHECK(llvm_mod->getFunction("sum_to"));
}

} // namespace ghoti::tests
