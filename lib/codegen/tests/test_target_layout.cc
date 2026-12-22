#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Type.h>
#include <llvm/TargetParser/Triple.h>

#include "codegen/target.hh"
#include "target/layout.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

// What LLVM's own data layout says each `type_layout` field is
[[nodiscard]] auto llvm_layout(const llvm::Triple& triple) -> target::type_layout {
    llvm::LLVMContext      ctx;
    const llvm::DataLayout dl{triple.computeDataLayout()};
    const auto             align{
        [&](llvm::Type* ty) { return static_cast<usize>(dl.getABITypeAlign(ty).value()); }};
    // Off x86 an `f80` is soft-float and stored as an `i80`
    auto* f80{triple.isX86() ? llvm::Type::getX86_FP80Ty(ctx) : llvm::Type::getIntNTy(ctx, 80)};
    std::array<usize, 11> vector_aligns{};
    for (usize k{0}; k < vector_aligns.size(); ++k) {
        vector_aligns[k] = align(llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 1U << k));
    }
    return {
        .ptr_bytes     = dl.getPointerSize(),
        .i64_align     = align(llvm::Type::getInt64Ty(ctx)),
        .i128_align    = align(llvm::Type::getInt128Ty(ctx)),
        .f64_align     = align(llvm::Type::getDoubleTy(ctx)),
        .f80_size      = static_cast<usize>(dl.getTypeAllocSize(f80).getFixedValue()),
        .f80_align     = align(f80),
        .vector_aligns = vector_aligns,
    };
}

} // namespace

TEST_CASE("ghoti's type layout table matches LLVM's data layout on every target it can build for") {
    std::vector<std::string_view> oses{"unknown"};
    for (const auto os : target::target_os_names()) { oses.emplace_back(os); }
    std::vector<std::string_view> abis{""};
    for (const auto abi : target::target_abi_names()) { abis.emplace_back(abi); }

    for (const auto& arch : codegen::available_archs()) {
        for (const auto os : oses) {
            for (const auto abi : abis) {
                const auto text{abi.empty() ? fmt::format("{}-unknown-{}", arch.name, os)
                                            : fmt::format("{}-unknown-{}-{}", arch.name, os, abi)};
                const llvm::Triple triple{llvm::Triple::normalize(text)};
                const auto         ours{target::type_layout::resolve(triple)};
                const auto         theirs{llvm_layout(triple)};
                INFO(triple.str() << ": an LLVM upgrade may have changed this target's layout");
                CHECK(ours.ptr_bytes == theirs.ptr_bytes);
                CHECK(ours.i64_align == theirs.i64_align);
                CHECK(ours.i128_align == theirs.i128_align);
                CHECK(ours.f64_align == theirs.f64_align);
                CHECK(ours.f80_size == theirs.f80_size);
                CHECK(ours.f80_align == theirs.f80_align);
                CHECK(ours.vector_aligns == theirs.vector_aligns);
            }
        }
    }
}

} // namespace ghoti::tests
