#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto ir_of(std::string_view source) -> std::string {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;
    auto                      ctx{helpers::checked_program(source)};
    const auto                llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    return helpers::ir_text(*llvm_mod);
}

} // namespace

TEST_CASE("An exhaustive enum's parameters, returns and loads carry its range") {
    const auto ir{ir_of(R"(
        const E = enum : u8 { a, b, c };
        pub const pick = fn(e: E, alt: &E): E {
            if (e == .a) return *alt;
            return e;
        };
    )")};
    CHECK(ir.contains("range(i8 0, 3) i8 @pick(i8 range(i8 0, 3) %e"));
    CHECK(ir.contains("!range"));
    CHECK(ir.contains("!noundef"));
}

TEST_CASE("A range wraps around an enum's values when they sit at both ends") {
    const auto ir{ir_of(R"(
        const E = enum : i8 { low = -1, zero, one };
        pub const same = fn(e: E): E { return e; };
    )")};
    CHECK(ir.contains("range(i8 -1, 2)"));
}

TEST_CASE("An enum that may hold any value, or that C hands over, carries no range") {
    const auto open{ir_of(R"(
        const E = enum : u8 { a, b, _ };
        pub const same = fn(e: E, at: &E): E { return if (e == .a) *at else e; };
    )")};
    CHECK_FALSE(open.contains("range"));

    const auto from_c{ir_of(R"(
        const E = enum : u8 { a, b, c };
        pub const same = fn(e: E) callconv(.c): E { return e; };
    )")};
    CHECK_FALSE(from_c.contains("range(i8"));
}

TEST_CASE("A load of a reference is never null and a load of an excluding field has its range") {
    const auto ir{ir_of(R"(
        const N = struct { @[excludes(0)] value: u32, plain: u32 = 0 };
        const Holder = struct<'r> { r: &'r u32 };
        pub const get = fn(n: &N): u32 { return n.value + n.plain; };
        pub const deref = fn(h: &Holder): u32 { return *h.r; };
    )")};
    CHECK(ir.contains("!nonnull"));
    CHECK(ir.contains("!range"));
    // Only the excluding field's load is ranged
    const auto count{[&](std::string_view needle) {
        usize found{0};
        for (auto at{ir.find(needle)}; at != std::string::npos; at = ir.find(needle, at + 1)) {
            ++found;
        }
        return found;
    }};
    CHECK(count(", !range") == 1);
}

} // namespace ghoti::tests
