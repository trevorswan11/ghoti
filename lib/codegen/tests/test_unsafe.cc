#include <string>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("runtime safety on: arithmetic and indexing emit guards") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(a: i32, b: i32, xs: []i32, i: i32): i32 {
            return a + b + xs[i];
        };
    )")};
    CHECK(ctx->sema_ctx.runtime_safety);

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("sadd.with.overflow"));
    CHECK(ir.contains("panic_handler"));
}

TEST_CASE("runtime safety off: no arithmetic or bounds guards are emitted") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(a: i32, b: i32, xs: []i32, i: i32): i32 {
            return a + b + xs[i];
        };
    )")};
    ctx->sema_ctx.runtime_safety = false;

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK_FALSE(ir.contains("with.overflow"));
    CHECK_FALSE(ir.contains("panic_handler"));
    CHECK_FALSE(ir.contains("safety.fail"));
}

TEST_CASE("runtime safety on: pointer dereference emits a null-pointer guard") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^i32): i32 {
            return *p;
        };
    )")};
    CHECK(ctx->sema_ctx.runtime_safety);

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("dereference of null pointer"));
    CHECK(ir.contains("panic_handler"));
}

TEST_CASE("runtime safety on: a pointer that becomes a reference or a slice is checked for null") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    const auto source{GENERATE(R"(
        const S = struct {
            x: i32,
            pub const get = fn(&self): i32 { return self.x; };
        };
        pub const f = fn(p: ^S): i32 { return p.get(); };
    )",
                               R"(
        pub const f = fn(p: ^u8, n: usize): usize { return @sliceFromPtr(p, n).len; };
    )")};
    auto       ctx{helpers::checked_program(source)};
    CHECK(ctx->sema_ctx.runtime_safety);

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK(ir.contains("dereference of null pointer"));
}

TEST_CASE("runtime safety off: pointer dereference emits no null-pointer guard") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        pub const f = fn(p: ^i32): i32 {
            return *p;
        };
    )")};
    ctx->sema_ctx.runtime_safety = false;

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    CHECK_FALSE(ir.contains("dereference of null pointer"));
    CHECK_FALSE(ir.contains("panic_handler"));
}

} // namespace ghoti::tests
