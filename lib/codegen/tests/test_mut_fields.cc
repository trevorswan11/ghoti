#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "codegen/llvm_scope.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

TEST_CASE("A `let` global that holds a `mut` field is writable storage, and others stay constant") {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;

    auto ctx{helpers::checked_program(R"(
        const Counter = struct { mut hits: u32, name: u8 };
        const Plain = struct { hits: u32, name: u8 };
        const Outer = struct { inner: [2]Counter };
        let LIVE: Counter = .{ .hits = 1, .name = 2 };
        let NESTED: Outer = .{ .inner = .{ .{ .hits = 1, .name = 2 }, .{ .hits = 3, .name = 4 } } };
        let FIXED: Plain = .{ .hits = 1, .name = 2 };
        let BORROWED: &Counter = &Counter{ .hits = 5, .name = 6 };
        pub const main = fn(): u32 {
            LIVE.hits += 1;
            NESTED.inner[1].hits += 1;
            BORROWED.hits += 1;
            return LIVE.hits + NESTED.inner[1].hits + FIXED.hits + BORROWED.hits;
        };
    )")};

    const auto llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    const auto constant{[&](std::string_view name) {
        const auto* global{llvm_mod->getNamedGlobal(name)};
        REQUIRE(global != nullptr);
        return global->isConstant();
    }};
    CHECK_FALSE(constant("LIVE"));
    CHECK_FALSE(constant("NESTED"));
    CHECK(constant("FIXED"));
    // What a reference to a literal points at is written through its `mut` field too
    for (const auto& global : llvm_mod->globals()) {
        if (global.getName().starts_with(".ref.data")) { CHECK_FALSE(global.isConstant()); }
    }
}

} // namespace ghoti::tests
