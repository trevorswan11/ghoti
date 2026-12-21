#include <string>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>

#include "compiler/codegen/opt_level.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/target/options.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A load or store through an under-aligned pointer or slice says so") {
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
    CHECK(ir.contains("load i32, ptr %"));
    CHECK(ir.contains(", align 1"));
    CHECK(ir.contains("store i32 %"));
}

TEST_CASE("Under-aligned pointers read unaligned memory and convert only to smaller alignments") {
    CHECK(helpers::compile_and_run(R"(
        const read = fn(p: ^align(1) u32): u32 { return *p; };
        pub const main = fn(): i32 {
            let mut bytes: [8]u8 = .{ 0, 0x44, 0x33, 0x22, 0x11, 0, 0, 0 };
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

TEST_CASE("@alignCast guards a runtime address only when it promises more alignment") {
    const auto tighten{helpers::analyze_accepted(R"(
        pub const tighten = fn(p: ^align(1) u32): ^u32 { return @alignCast(^u32, p); };
    )")
                           .gir()};
    CHECK(tighten.contains("incorrect alignment"));
    CHECK_FALSE(helpers::analyze_accepted(R"(
        pub const same = fn(p: ^align(8) u32): ^u32 { return @alignCast(^u32, p); };
    )")
                    .gir()
                    .contains("incorrect alignment"));
}

TEST_CASE("@alignCast of a runtime address that isn't aligned panics", "[.panic]") {
    const auto code{helpers::compile_and_run(R"(
        let mut words: [2]u32 = .{ 0, 0 };
        pub const main = fn(): i32 {
            let base = @intFromPtr(^mut words[0]);
            let odd = @ptrFromInt(^align(1) u32, base + 1);
            let tight = @alignCast(^u32, odd);
            return if (@intFromPtr(tight) & 1 == 1) 42 else 0;
        };
    )")};
    CHECK(code != 0);
    CHECK(code != 42);
}

TEST_CASE("@alignCast of an address known at compile time is checked there") {
    helpers::expect_diagnostics(
        "const p = @alignCast(^u32, @ptrFromInt(^align(1) u32, 0x1001));",
        sema::diagnostic{sema::error::COMPTIME_EVALUATION_FAILED, std::pair{0UZ, 38UZ}});
    CHECK(helpers::compile_and_run(R"(
        const at = @alignCast(^u32, @ptrFromInt(^align(1) u32, 0x1000));
        pub const main = fn(): i32 { return if (@intFromPtr(at) == 0x1000) 0 else 1; };
    )") == 0);
}

TEST_CASE("Aligned pointer and slice types work as values and in reflection") {
    CHECK(helpers::compile_and_run(R"(
        const Bytes = []align(1) u32;
        const Exact = [:0]align(2) mut u16;
        const Loose = ^align(1) u32;
        const Built = @Pointer(u32, true, false, .some(2));
        const Plain = @Slice(u8);
        pub const main = fn(): i32 {
            if (@typeInfo(Bytes).slice.alignment.unwrap() != 1) { return 1; }
            if (@typeInfo(Exact).slice.alignment.unwrap() != 2 or !@typeInfo(Exact).slice.sentinel) {
                return 2;
            }
            if (@typeInfo(Loose).pointer.alignment.unwrap() != 1) { return 3; }
            if (@typeInfo(^u32).pointer.alignment.is_some()) { return 4; }
            if (@typeInfo(&u32).reference.alignment.is_some()) { return 5; }
            if (Built != ^align(2) mut u32) { return 6; }
            if (Plain != []u8) { return 7; }
            if (@sizeOf([]align(1) u32) != @sizeOf([]u32)) { return 8; }
            return 0;
        };
    )") == 0);
    helpers::expect_compile_error(R"(
        const Bad = @Pointer(u32, false, false, .some(3));
        pub const main = fn(): i32 { let p: Bad = @ptrFromInt(Bad, 4); return 0; };
    )");
    helpers::expect_compile_error(R"(
        const Bad = @Reference(u32, false, false, .some(4));
        pub const main = fn(): i32 { let x: u32 = 1; let r: Bad = &x; return 0; };
    )");
}

TEST_CASE("An auto pattern under an aligned pointer or slice keeps the alignment") {
    CHECK(helpers::compile_and_run(R"(
        const first = fn(p: ^align(1) auto): @TypeOf(p) { return p; };
        const items = fn(s: []align(1) auto): @TypeOf(s) { return s; };
        pub const main = fn(): i32 {
            let word: u32 = 7;
            let words: [2]u16 = .{ 3, 4 };
            let p = first(^word);
            let s = items(words[0..]);
            if (@TypeOf(p) != ^align(1) u32) { return 1; }
            if (@TypeOf(s) != []align(1) u16) { return 2; }
            return if (*p == 7 and s[1] == 4) 0 else 3;
        };
    )") == 0);
}

TEST_CASE("A pointer stepped by `n` keeps only the alignment the step leaves it (#1055)") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        pub const one = fn(p: ^align(16) u32): u32 { return *(p + 1); };
        pub const four = fn(p: ^align(16) u32): u32 { return *(p + 4); };
        pub const back = fn(p: ^align(16) u32): u32 { return *(p - 2); };
        pub const any = fn(p: ^align(16) u16, n: usize): u16 { return *(p + n); };
    )")};
    auto llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto ir{helpers::ir_text(*llvm_mod)};
    INFO(ir);
    CHECK(ir.contains("load i32, ptr %ptr.step, align 4"));
    CHECK(ir.contains("load i32, ptr %ptr.step, align 16"));
    CHECK(ir.contains("load i32, ptr %ptr.step, align 8"));
    CHECK(ir.contains("load i16, ptr %ptr.step, align 2"));

    // `p + 1` no longer promises what an `^align(16)` parameter asks for, and `p + 16` does
    CHECK(helpers::raised(R"(
        const take = fn(p: ^align(16) u8): u8 { return *p; };
        pub const f = fn(p: ^align(16) u8): u8 { return take(p + 1); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK_FALSE(helpers::raised(R"(
        const take = fn(p: ^align(16) u8): u8 { return *p; };
        pub const f = fn(p: ^align(16) u8): u8 { return take(p + 16); };
    )",
                                sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
