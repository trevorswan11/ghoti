#include "target/layout.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <string_view>

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Type.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "target/triple.hh"

namespace ghoti::target {

namespace {

// Scratch context for asking a data layout about scalar types, which need a context to exist
[[nodiscard]] auto dl_context() -> llvm::LLVMContext& {
    thread_local llvm::LLVMContext ctx;
    return ctx;
}

} // namespace

auto type_layout::vector_align(u64 bits) const noexcept -> usize {
    for (usize k{0}; k < vector_aligns.size(); ++k) {
        if (bits == (u64{8} << k)) { return vector_aligns[k]; }
    }
    return static_cast<usize>(std::bit_ceil(std::max<u64>((bits + 7) / 8, 1)));
}

auto type_layout::vector_size(u64 bits) const noexcept -> usize {
    const auto align{vector_align(bits)};
    return static_cast<usize>(((bits + 7) / 8 + align - 1) / align * align);
}

auto type_layout::resolve(const llvm::DataLayout& dl, const llvm::Triple& triple) -> type_layout {
    auto&                 ctx{dl_context()};
    auto* f80{triple.isX86() ? llvm::Type::getX86_FP80Ty(ctx) : llvm::Type::getIntNTy(ctx, 80)};
    std::array<usize, 11> vector_aligns{};
    for (usize k{0}; k < vector_aligns.size(); ++k) {
        auto* bytes{llvm::FixedVectorType::get(llvm::Type::getInt8Ty(ctx), 1U << k)};
        vector_aligns[k] = static_cast<usize>(dl.getABITypeAlign(bytes).value());
    }
    return type_layout{
        .ptr_bytes  = dl.getPointerSize(),
        .i64_align  = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getInt64Ty(ctx)).value()),
        .i128_align = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getInt128Ty(ctx)).value()),
        .f64_align  = static_cast<usize>(dl.getABITypeAlign(llvm::Type::getDoubleTy(ctx)).value()),
        .f80_size   = static_cast<usize>(dl.getTypeAllocSize(f80).getFixedValue()),
        .f80_align  = static_cast<usize>(dl.getABITypeAlign(f80).value()),
        .vector_aligns = vector_aligns,
    };
}

auto type_layout::resolve(const llvm::Triple& triple) -> type_layout {
    return resolve(llvm::DataLayout{triple.computeDataLayout()}, triple);
}

auto type_layout::resolve(stdx::option<std::string_view> triple_str) -> type_layout {
    return resolve(resolve_target_triple(triple_str));
}

} // namespace ghoti::target
