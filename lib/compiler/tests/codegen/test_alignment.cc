#include <string>

#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A load or store through an under-aligned pointer or slice says so") {
    // `^align(1) u32` and `[]align(1) u32` don't promise `u32`'s own alignment (#430)
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        pub const read = fn(p: ^align(1) u32): u32 { return *p; };
        pub const write = fn(p: ^align(1) mut u32, v: u32): void { *p = v; };
        pub const second = fn(s: []align(1) u32): u32 { return s[1]; };
        pub const natural = fn(p: ^u32): u32 { return *p; };
    )")};
    auto              llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod, &llvm::errs()));

    const auto ir{helpers::ir_text(*llvm_mod)};
    INFO(ir);
    CHECK(ir.contains("load i32, ptr %"));
    CHECK(ir.contains(", align 1"));
    CHECK(ir.contains("store i32 %"));
}

TEST_CASE("Under-aligned pointers read unaligned memory and convert only to smaller alignments") {
    CHECK(helpers::compile_and_run(R"(
        const read = fn(p: ^align(1) u32): u32 { return *p; };
        pub const main = fn(): i32 {
            let mut bytes: [8]mut u8 = .{ 0, 0x44, 0x33, 0x22, 0x11, 0, 0, 0 };
            let at: ^align(1) mut u32 = @ptrCast(^align(1) mut u32, ^mut bytes[1]);
            let value = read(at);
            *at = 0x01020304;
            let natural: ^u32 = @ptrCast(^u32, ^mut bytes[4]);
            let loosened: ^align(1) u32 = natural;
            return if (value == 0x11223344 and bytes[1] == 4 and @intFromPtr(loosened) != 0)
                0
            else
                1;
        };
    )") == 0);

    // A pointer can't promise more alignment than it has without `@alignCast`
    helpers::expect_compile_error(R"(
        pub const f = fn(p: ^align(1) u32): ^u32 { return p; };
    )");
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut word: u32 = 9;
            let loose: ^align(1) u32 = ^word;
            let tight = @alignCast(^u32, loose);
            return @intCast(i32, *tight);
        };
    )") == 9);
    helpers::expect_compile_error("pub const f = fn(p: ^align(3) u32): void {};");
}

} // namespace ghoti::tests
