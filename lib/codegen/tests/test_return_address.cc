#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("LLVM lowering for @returnAddress") {
    llvm::LLVMContext context;

    auto ctx{helpers::checked_program(R"(
        pub const get_caller_addr = fn(): usize {
            return @returnAddress();
        };
    )")};

    const auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};

    const bool broken{llvm::verifyModule(*llvm_mod)};
    CHECK_FALSE(broken);

    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("llvm.returnaddress"));
    CHECK(ir.contains("ptrtoint"));
}

} // namespace ghoti::tests
