#include <string>

#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("@atomicLoad lowers to an atomic load with the requested ordering") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut i32): i32 {
            return @atomicLoad(i32, p, builtin.MemoryOrder.seq_cst);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("load atomic i32"));
    CHECK(ir.contains("seq_cst"));
}

TEST_CASE("@atomicStore lowers to an atomic store with the requested ordering") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut i32): void {
            @atomicStore(p, 1, builtin.MemoryOrder.release);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("store atomic i32"));
    CHECK(ir.contains("release"));
}

TEST_CASE("@atomicRmw lowers to an atomicrmw instruction using the requested op") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut i32): i32 {
            return @atomicRmw(i32, p, builtin.AtomicRmwOp.add, 1, builtin.MemoryOrder.seq_cst);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("atomicrmw add"));
}

TEST_CASE("@cmpxchgWeak lowers to a weak cmpxchg instruction") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut i32, out: ^mut i32): bool {
            return @cmpxchgWeak(i32, p, 0, 1, builtin.MemoryOrder.seq_cst,
                                builtin.MemoryOrder.relaxed, out);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("cmpxchg weak"));
}

TEST_CASE("@cmpxchgStrong lowers to a (non-weak) cmpxchg instruction") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut i32, out: ^mut i32): bool {
            return @cmpxchgStrong(i32, p, 0, 1, builtin.MemoryOrder.seq_cst,
                                  builtin.MemoryOrder.relaxed, out);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("cmpxchg "));
    CHECK_FALSE(ir.contains("cmpxchg weak"));
}

TEST_CASE("@fence lowers to a standalone fence instruction") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(): void {
            @fence(builtin.MemoryOrder.acq_rel);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("fence acq_rel"));
}

} // namespace ghoti::tests
