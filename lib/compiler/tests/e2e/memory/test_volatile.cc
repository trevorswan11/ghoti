#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Volatile enum variable with implicit member access compiles and runs (issue 286)") {
    CHECK(helpers::compile_and_run(R"(
        const State = enum : i32 {
            INIT_PULL_LINE_LOW,
            INPUT_JUST_ENABLED,
            HIGH_ACK,
            BIT_READ_RISING,
            READ_COMPLETE,
            ERROR_STATE
        };

        let mut currentState: volatile State = .READ_COMPLETE;

        pub const main = fn(): i32 {
            if (currentState == .READ_COMPLETE) {
                currentState = .HIGH_ACK;
                if (currentState == .HIGH_ACK) {
                    return 0;
                }
            }
            return 1;
        };
    )") == 0);
}

TEST_CASE("Volatile local enum variable with implicit member access compiles and runs") {
    CHECK(helpers::compile_and_run(R"(
        const State = enum : i32 {
            A,
            B,
            C
        };

        pub const main = fn(): i32 {
            let mut s: volatile State = .B;
            if (s != .B) { return 1; }
            s = .C;
            if (s != .C) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Volatile global variable with constant initializer compiles and runs (issue 287)") {
    CHECK(helpers::compile_and_run(R"(
        let mut current_reading_bit_idx: volatile i32 = 0;
        let mut neg_val: volatile i32 = -100;
        let mut flag: volatile bool = true;
        let mut expr_val: volatile i32 = 10 + 20 * 2;

        pub const main = fn(): i32 {
            if (current_reading_bit_idx != 0) { return 1; }
            if (neg_val != -100) { return 2; }
            if (!flag) { return 3; }
            if (expr_val != 50) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Volatile local and global variable loads and stores operate correctly at runtime") {
    CHECK(helpers::compile_and_run(R"(
        let mut g_vol: volatile i32 = 10;

        pub const main = fn(): i32 {
            let mut loc_vol: volatile i32 = 20;
            g_vol = g_vol + 5;
            loc_vol = loc_vol + 10;
            g_vol += 2;
            loc_vol *= 2;
            if (g_vol != 17) { return 1; }
            if (loc_vol != 60) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Volatile pointer load and store operate correctly at runtime") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: volatile i32 = 42;
            let p: ^mut volatile i32 = ^mut x;
            *p = 99;
            if (x != 99) { return 1; }
            if (*p != 99) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Volatile struct field access and mutation operate correctly at runtime") {
    CHECK(helpers::compile_and_run(R"(
        const DeviceRegisters = struct {
            status: i32,
            control: i32,
            data: i32,
        };

        let mut regs: volatile DeviceRegisters = DeviceRegisters{
            .status = 1,
            .control = 2,
            .data = 3,
        };

        pub const main = fn(): i32 {
            if (regs.status != 1) { return 1; }
            if (regs.control != 2) { return 1; }
            if (regs.data != 3) { return 1; }
            regs.data = 42;
            regs.control = 10;
            if (regs.data != 42) { return 2; }
            if (regs.control != 10) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Volatile array indexing and mutation operate correctly at runtime") {
    CHECK(helpers::compile_and_run(R"(
        let mut buffer: [4uz]volatile i32 = [4uz]volatile i32{10, 20, 30, 40};

        pub const main = fn(): i32 {
            if (buffer[0uz] != 10) { return 1; }
            if (buffer[1uz] != 20) { return 1; }
            if (buffer[2uz] != 30) { return 1; }
            if (buffer[3uz] != 40) { return 1; }
            buffer[2uz] = 99;
            if (buffer[2uz] != 99) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Type inference on volatile variable does not infer volatile type") {
    CHECK(helpers::compile_and_run(R"(
        let mut vol_val: volatile i32 = 10;

        pub const main = fn(): i32 {
            let mut copy = vol_val;
            copy = copy + 5;
            if (copy != 15) { return 1; }
            if (vol_val != 10) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("Reading volatile variable is rejected in const eval") {
    helpers::expect_compile_error(R"(
        let mut vol_val: volatile i32 = 10;
        const bad_const: i32 = vol_val;
        pub const main = fn(): void {};
    )");
}

TEST_CASE("volatile qualifies a value, never a pointer, reference, slice, or array itself") {
    SECTION("Bad direct types") {
        const auto [type, message]{GENERATE(
            std::pair{"volatile ^u32", "`volatile` can't qualify '^u32' itself"},
            std::pair{"volatile &mut i32", "`volatile` can't qualify '&mut i32' itself"},
            std::pair{"volatile []u8", "`volatile` can't qualify '[]u8' itself"},
            std::pair{"^volatile ^mut volatile u32",
                      "`volatile` can't qualify '^mut volatile u32' itself"},
            std::pair{"volatile [4]i32", "`volatile` on an array qualifies its elements"},
            std::pair{"[2]volatile [4]i32", "`volatile` on an array qualifies its elements"},
            std::pair{"volatile volatile u32", "'volatile u32' is already volatile"})};

        const auto result{helpers::resolve_diags(
            fmt::format("const f = fn(): void {{ let p: {} = undefined; _ = p; }};", type))};
        CHECK(result.message_contains(message));
    }

    SECTION("An alias is checked by what it names") {
        CHECK(helpers::resolve_diags("const P = ^u32; const f = fn(): void { let p: volatile P = "
                                     "undefined; _ = p; };")
                  .has_code(sema::error::ILLEGAL_VOLATILE_QUALIFIER));
    }
}

TEST_CASE("Every access to a volatile array or slice element is volatile") {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(R"(
        let mut ga: [4]volatile i32 = .{1, 2, 3, 4};
        let mut gs: []mut volatile i32 = undefined;
        export const f = fn(i: usize): i32 {
            ga[i] = 5555;
            gs[i] = 6666;
            return ga[i] + gs[i];
        };
    )")};
    auto              llvm_mod{UNWRAP(helpers::emit_llvm_ir(*ctx, context))};
    const auto        ir{helpers::ir_text(*llvm_mod)};
    // Values no line or column of a bounds check's source location is stored as
    CHECK(ir.contains("store volatile i32 5555"));
    CHECK(ir.contains("store volatile i32 6666"));
    CHECK_FALSE(ir.contains("store i32 5555"));
    CHECK_FALSE(ir.contains("store i32 6666"));
}

} // namespace ghoti::tests
