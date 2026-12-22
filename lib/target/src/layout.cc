#include "target/layout.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <string_view>

#include <llvm/TargetParser/ARMTargetParser.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "target/triple.hh"

namespace ghoti::target {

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

auto type_layout::resolve(const llvm::Triple& triple) -> type_layout {
    // Most targets: 64-bit integers and floats on 8 bytes, wider integers on 16 where the target is
    // 64-bit, and every vector on its own size
    type_layout layout{
        .ptr_bytes     = normalized_target_ptr_bits(triple) / 8,
        .i64_align     = 8,
        .i128_align    = triple.isArch64Bit() || triple.isWasm() ? 16U : 8U,
        .f64_align     = 8,
        .f80_size      = 16,
        .f80_align     = 0,
        .vector_aligns = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1'024},
    };
    switch (triple.getArch()) {
    case llvm::Triple::x86:
        layout.i128_align = 16;
        if (triple.isOSDarwin()) {
            layout.i64_align = 4;
            layout.f64_align = 4;
            layout.f80_align = 16;
        } else if (triple.isOSWindows()) {
            // The MSVC `long double` is a `double`, so only its own `f80` keeps 16 bytes
            layout.f80_size  = triple.isWindowsMSVCEnvironment() ? 16 : 12;
            layout.f80_align = triple.isWindowsMSVCEnvironment() ? 16 : 4;
        } else {
            layout.i64_align = 4;
            layout.f64_align = 4;
            layout.f80_size  = 12;
            layout.f80_align = 4;
        }
        break;
    case llvm::Triple::x86_64: layout.f80_align = 16; break;
    // Darwin's arm64_32 has 32-bit pointers; the triple elsewhere keeps AArch64's
    case llvm::Triple::aarch64_32:
        layout.ptr_bytes  = triple.isOSDarwin() ? 4 : 8;
        layout.i128_align = 16;
        break;
    case llvm::Triple::arm:
    case llvm::Triple::armeb:
    case llvm::Triple::thumb:
    case llvm::Triple::thumbeb:
        if (llvm::ARM::computeTargetABI(triple, "") == llvm::ARM::ARM_ABI_APCS) {
            layout.i64_align        = 4;
            layout.i128_align       = 4;
            layout.f64_align        = 4;
            layout.f80_size         = 12;
            layout.vector_aligns[3] = 4;
            layout.vector_aligns[4] = 4;
        } else {
            layout.vector_aligns[4] = 8;
        }
        break;
    default: break;
    }

    // Off x86 an `f80` is the `i80` it is stored as, aligned as the target's widest integer
    if (layout.f80_align == 0) { layout.f80_align = layout.i128_align; }
    return layout;
}

auto type_layout::resolve(stdx::option<std::string_view> triple_str) -> type_layout {
    return resolve(resolve_target_triple(triple_str));
}

} // namespace ghoti::target
