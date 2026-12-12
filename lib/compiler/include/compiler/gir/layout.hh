#pragma once

#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "compiler/sema/type.hh"

namespace ghoti::gir {

[[nodiscard]] auto align_of(const sema::type& type, const codegen::type_layout& layout) -> usize;
[[nodiscard]] auto size_of(const sema::type& type, const codegen::type_layout& layout) -> usize;
[[nodiscard]] auto struct_field_align(const sema::types::struct_t& st,
                                      usize                        idx,
                                      const codegen::type_layout&  layout) -> usize;

// A slice lowers to { ptr: T*, len: usize } everywhere it is constructed or indexed.
constexpr u64 SLICE_PTR_FIELD_INDEX{0};
constexpr u64 SLICE_LEN_FIELD_INDEX{1};

// Array's lengths are compile time constants, so they only have to store a pointer
constexpr u64 ARRAY_PTR_FIELD_INDEX{0};

// Where a tagged union keeps its tag and its payload
struct union_layout {
    u16   tag_bits; // the unsigned integer at offset 0 that holds the active variant's index
    usize payload_offset;
    usize size;
    usize align;
};

// The one place that decides a tagged union's layout
[[nodiscard]] auto union_layout_of(const sema::types::union_t& un,
                                   const codegen::type_layout& layout) -> union_layout;

} // namespace ghoti::gir
