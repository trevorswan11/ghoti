#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "codegen/target.hh"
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

TEST_CASE("An atomic `bool` is read and written as the byte it is in memory") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut bool): bool {
            @atomicStore(p, true, .seq_cst);
            let mut seen = false;
            _ = @cmpxchgStrong(bool, p, true, false, .seq_cst, .seq_cst, &mut seen);
            return @atomicRmw(bool, p, .bxor, seen, .seq_cst) and @atomicLoad(bool, p, .seq_cst);
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("store atomic i8"));
    CHECK(ir.contains("load atomic i8"));
    CHECK(ir.contains("atomicrmw xor ptr"));
    CHECK(ir.contains("cmpxchg ptr"));
    CHECK_FALSE(ir.contains("atomic i1"));
    CHECK_FALSE(ir.contains(", i1 true seq_cst"));
}

TEST_CASE("An atomic float adds and orders as a float and is compared by its bits") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^mut f64): f64 {
            _ = @atomicRmw(f64, p, .add, 1.5, .seq_cst);
            _ = @atomicRmw(f64, p, .sub, 1.5, .seq_cst);
            _ = @atomicRmw(f64, p, .max, 1.5, .seq_cst);
            _ = @atomicRmw(f64, p, .min, 1.5, .seq_cst);
            let mut seen: f64 = 0;
            _ = @cmpxchgWeak(f64, p, 1.5, 2.5, .seq_cst, .seq_cst, &mut seen);
            return seen;
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("atomicrmw fadd"));
    CHECK(ir.contains("atomicrmw fsub"));
    CHECK(ir.contains("atomicrmw fmax"));
    CHECK(ir.contains("atomicrmw fmin"));
    CHECK(ir.contains("cmpxchg weak ptr"));
    CHECK(ir.contains(", i64 "));
}

TEST_CASE("An atomic `max` and `min` order as the integer's own type does") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;
    const bool                is_signed{GENERATE(true, false)};
    CAPTURE(is_signed);

    auto ctx{helpers::checked_program(fmt::format(R"(
        pub const f = fn(p: ^mut {0}): {0} {{
            _ = @atomicRmw({0}, p, .max, 1, .seq_cst);
            return @atomicRmw({0}, p, .min, 1, .seq_cst);
        }};
    )",
                                                  is_signed ? "i32" : "u32"))};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains(is_signed ? "atomicrmw max" : "atomicrmw umax"));
    CHECK(ir.contains(is_signed ? "atomicrmw min" : "atomicrmw umin"));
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

TEST_CASE("@spinLoopHint lowers to the target's pause instruction, or to nothing") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;
    const auto [triple, pause]{GENERATE(table<std::string_view, std::string_view>({
        {"x86_64-unknown-linux-gnu", R"(asm sideeffect "pause")"},
        {"i686-unknown-linux-gnu", R"(asm sideeffect "pause")"},
        {"aarch64-unknown-linux-gnu", R"(asm sideeffect "isb")"},
        {"arm-unknown-linux-gnueabihf", R"(asm sideeffect "yield")"},
        {"riscv64-unknown-linux-gnu", R"(asm sideeffect ".insn i 0x0F, 0, x0, x0, 0x010")"},
        {"wasm32-unknown-unknown", ""},
    }))};
    CAPTURE(triple);

    auto ctx{helpers::checked_program(R"(
        pub const spin = fn(): void {
            @spinLoopHint();
        };
    )",
                                      {},
                                      triple,
                                      false)};
    codegen::initialize_all_targets();
    auto       machine{UNWRAP(codegen::create_target_machine({.triple_str = std::string{triple}}))};
    const auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(
        *ctx, context, {.target_machine = machine.get(), .level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    if (pause.empty()) {
        CHECK_FALSE(ir.contains("asm sideeffect"));
    } else {
        CHECK(ir.contains(pause));
    }
}

} // namespace ghoti::tests
