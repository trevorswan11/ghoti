#pragma once

#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "target/layout.hh"
#include "types/type.hh"
#include "types/valid_range.hh"
#include "support/int128.hh"

namespace ghoti::gir {

[[nodiscard]] auto align_of(const types::type& type, const target::type_layout& layout) -> usize;
[[nodiscard]] auto size_of(const types::type& type, const target::type_layout& layout) -> usize;
[[nodiscard]] auto struct_field_align(const types::struct_t&     st,
                                      usize                      idx,
                                      const target::type_layout& layout) -> usize;

// Whether ghoti places a struct's fields in an order of its own: neither `extern`, `packed` nor
// `@[layout(.declared)]`
[[nodiscard]] auto reorders_fields(const types::struct_t& st) noexcept -> bool;

// Where each field of a struct that isn't bit-packed starts, in bytes, by declaration index
[[nodiscard]] auto struct_field_offsets(const types::struct_t&     st,
                                        const target::type_layout& layout) -> std::vector<usize>;
[[nodiscard]] auto struct_field_offset(const types::struct_t&     st,
                                       usize                      idx,
                                       const target::type_layout& layout) -> usize;

// Where each capture of a closure's record starts, in bytes, by capture index
[[nodiscard]] auto closure_capture_offsets(const types::closure_t&    closure,
                                           const target::type_layout& layout) -> std::vector<usize>;
[[nodiscard]] auto closure_capture_offset(const types::closure_t&    closure,
                                          usize                      idx,
                                          const target::type_layout& layout) -> usize;

// A slice lowers to { ptr: T*, len: usize } everywhere it is constructed or indexed.
constexpr u64 SLICE_PTR_FIELD_INDEX{0};
constexpr u64 SLICE_LEN_FIELD_INDEX{1};

// Array's lengths are compile time constants, so they only have to store a pointer
constexpr u64 ARRAY_PTR_FIELD_INDEX{0};

// A scalar inside a type that has values to spare, which a tagged union can keep its tag in
struct niche {
    usize             offset; // of the scalar from the start of the type
    types::valid_range valid;
    bool              is_pointer;
};

// The scalar of `type` with the most spare values, the first of several that tie
[[nodiscard]] auto niche_of(const types::type& type, const target::type_layout& layout)
    -> stdx::option<niche>;

// A tag apart from the payload: an unsigned integer at offset 0 holding the variant's index
struct separate_tag {
    u16   bits;
    usize payload_offset;
};

// A tag kept in the one sized payload's niche: the union is laid out as that payload, and the
// `k`th of the other variants, in declaration order, is the niche's `k`th spare value
struct niche_filled {
    usize data_variant;
    niche at;

    // The spare value that stands for `variant`, which isn't the data variant
    [[nodiscard]] constexpr auto value_of(usize variant) const noexcept -> u128 {
        return at.valid.spare_at(variant < data_variant ? variant : variant - 1);
    }
};

// Where a tagged union keeps its tag and its payload
struct union_layout {
    stdx::variant<separate_tag, niche_filled> tag;
    usize                                     size;
    usize                                     align;
};

// The one place that decides a tagged union's layout
[[nodiscard]] auto union_layout_of(const types::union_t& un, const target::type_layout& layout)
    -> union_layout;

} // namespace ghoti::gir
