#pragma once

#include <array>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace llvm {

class DataLayout;
class Triple;

} // namespace llvm

namespace ghoti::target {

// The scalar sizes and alignments that vary by target, read from LLVM's data layout so ghoti's
// struct layout matches both the LLVM types it lowers to and C (i386 SysV aligns `f64` and
// 64-bit ints to 4 inside structs, and its `f80` is 12 bytes)
struct type_layout {
    usize ptr_bytes;
    usize i64_align;
    // Every integer wider than 64 bits, which LLVM aligns as `i128`, or as its widest integer
    usize i128_align;
    usize f64_align;
    usize f80_size;
    usize f80_align;
    // The ABI alignment of a vector exactly `8 << k` bits wide, which a target may set apart from
    // its natural (size rounded up to a power of two) alignment
    std::array<usize, 11> vector_aligns;

    // A `bits`-wide vector's ABI alignment and allocated size, as LLVM lays it out
    [[nodiscard]] auto vector_align(u64 bits) const noexcept -> usize;
    [[nodiscard]] auto vector_size(u64 bits) const noexcept -> usize;

    // Off x86 an `f80` is soft-float, stored and aligned as the 80-bit integer that holds it
    [[nodiscard]] static auto resolve(const llvm::DataLayout& dl, const llvm::Triple& triple)
        -> type_layout;
    [[nodiscard]] static auto resolve(const llvm::Triple& triple) -> type_layout;
    [[nodiscard]] static auto resolve(stdx::option<std::string_view> triple_str = stdx::none)
        -> type_layout;
};

} // namespace ghoti::target
