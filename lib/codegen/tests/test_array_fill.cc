#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/raw_ostream.h>
#include <stdx/types.hh>

#include "codegen/opt_level.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto store_count(std::string_view source) -> usize {
    llvm::LLVMContext context;
    auto              ctx{helpers::checked_program(source)};
    const auto        llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    CHECK_FALSE(llvm::verifyModule(*llvm_mod, &llvm::errs()));
    const auto ir{helpers::ir_text(*llvm_mod)};
    usize      count{0};
    for (auto at{ir.find(" store ")}; at != std::string::npos; at = ir.find(" store ", at + 1)) {
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE("A long array of one known element is filled by a loop, not element by element") {
    // An enum is no plain number, so it isn't hoisted into a read-only global
    CHECK(store_count(R"(
        const Cell = enum { empty, wall };
        pub const main = fn(): i32 {
            let mut grid: [4096]Cell = @splat(.wall);
            return @intCast(i32, @backingInt(grid[4095]));
        };
    )") < 64);
    CHECK(store_count(R"(
        const P = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            let mut ps: [4096]P = @splat(.{ .x = 1, .y = 2 });
            return ps[4095].y;
        };
    )") < 64);
}

} // namespace ghoti::tests
