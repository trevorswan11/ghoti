#include "compiler/gir/layout.hh"

#include <algorithm>
#include <bit>
#include <ranges>
#include <utility>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/codegen/target.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/callables.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/type/numbers.hh"
#include "compiler/sema/type/ownership.hh"
#include "compiler/sema/type/vectors.hh"
#include "compiler/sema/valid_range.hh"

namespace ghoti::gir {

namespace {

[[nodiscard]] auto int_abi_bytes(u16 bits) -> usize {
    if (bits == 0) { return 0; }
    return std::bit_ceil((static_cast<usize>(bits) + 7) / 8);
}

// Integers wider than 32 bits and at most 64 take the target's 64-bit alignment
[[nodiscard]] auto int_abi_align(u16 bits, const codegen::type_layout& layout) -> usize {
    if (bits > 32 && bits <= 64) { return layout.i64_align; }
    return std::max<usize>(int_abi_bytes(bits), 1);
}

[[nodiscard]] auto is_tagged(const sema::types::union_t& un) -> bool {
    return !un.is_untagged && !un.is_bit_packed();
}

// The widest and the most aligned payload, ignoring the tag
[[nodiscard]] auto payload_extent(const sema::types::union_t& un,
                                  const codegen::type_layout& layout) -> std::pair<usize, usize> {
    usize max_size{0};
    usize max_align{1};
    for (const auto field : un.fields) {
        if (!field) { continue; }
        // An `extern packed` union is aligned to one byte whatever it holds, as its struct is
        if (!(un.is_packed && un.is_c_abi)) {
            max_align = std::max(max_align, align_of(*field, layout));
        }
        max_size = std::max(max_size, size_of(*field, layout));
    }
    return {max_size, max_align};
}

// `union(E)` keeps its tag in `E`'s backing integer, any other in the smallest unsigned integer
[[nodiscard]] auto tag_bits_of(const sema::types::union_t& un, const codegen::type_layout& layout)
    -> u16 {
    if (un.tag_enum) {
        return static_cast<u16>(std::max<usize>(size_of(*un.tag_enum, layout), 1) * 8);
    }
    const auto variants{un.fields.size()};
    if (variants <= (1UZ << 8)) { return 8; }
    return variants <= (1UZ << 16) ? 16 : 32;
}

[[nodiscard]] auto round_up(usize value, usize align) -> usize {
    return align > 0 ? (value + align - 1) / align * align : value;
}

[[nodiscard]] auto capture_field_align(const sema::types::closure_capture& capture,
                                       const codegen::type_layout&         layout) -> usize {
    return align_of(*capture.storage_type, layout);
}

[[nodiscard]] auto capture_field_size(const sema::types::closure_capture& capture,
                                      const codegen::type_layout&         layout) -> usize {
    return size_of(*capture.storage_type, layout);
}

[[nodiscard]] auto vector_bits(const sema::types::vector& vec, const codegen::type_layout& layout)
    -> u64 {
    return sema::vector_bits(vec, static_cast<u32>(layout.ptr_bytes) * 8);
}

// Walks an aggregate's fields in order, keeping the niche with the most spare values
struct field_niches {
    explicit field_niches(const codegen::type_layout& target) : layout{target} {}

    // `valid` is what a field with `@[excludes(...)]` may hold
    auto add(const sema::type&               field,
             usize                           align,
             stdx::option<sema::valid_range> valid = stdx::none) -> void {
        offset = round_up(offset, align);
        const auto found{
            valid ? stdx::option<niche>{niche{.offset = 0, .valid = *valid, .is_pointer = false}}
                  : niche_of(field, layout)};
        if (found && (!best || found->valid.spare() > best->valid.spare())) {
            best = niche{.offset     = offset + found->offset,
                         .valid      = found->valid,
                         .is_pointer = found->is_pointer};
        }
        offset += size_of(field, layout);
    }

    const codegen::type_layout& layout;
    usize                       offset{0};
    stdx::option<niche>         best{};
};

} // namespace

auto struct_field_align(const sema::types::struct_t& st,
                        usize                        idx,
                        const codegen::type_layout&  layout) -> usize {
    // An `extern packed` field sits wherever the last ends, as under C's `packed` attribute
    const auto natural{st.is_packed && st.is_c_abi ? usize{1} : align_of(*st.fields[idx], layout)};
    return std::max(natural,
                    static_cast<usize>(sema::to_bytes_or_zero(st.explicit_field_alignment(idx))));
}

auto struct_field_offset(const sema::types::struct_t& st,
                         usize                        idx,
                         const codegen::type_layout&  layout) -> usize {
    usize offset{0};
    for (usize i{0}; i <= idx; ++i) {
        if (!st.fields[i]) { continue; }
        offset = round_up(offset, std::max<usize>(struct_field_align(st, i, layout), 1));
        if (i < idx) { offset += size_of(*st.fields[i], layout); }
    }

    return offset;
}

auto niche_of(const sema::type& type, const codegen::type_layout& layout) -> stdx::option<niche> {
    PROFILE_FUNCTION();
    const auto ptr_bits{static_cast<u16>(layout.ptr_bytes * 8)};
    // A pointer that is never null spares the one value 0
    const auto non_null{[&](usize offset) {
        sema::valid_range valid{.start = 1, .end = 0, .bits = ptr_bits};
        valid.end = valid.mask();
        return niche{.offset = offset, .valid = valid, .is_pointer = true};
    }};
    // An integer scalar at the start of the type
    const auto ranged{[](sema::valid_range valid) -> stdx::option<niche> {
        if (valid.spare() == 0) { return stdx::none; }
        return niche{.offset = 0, .valid = valid, .is_pointer = false};
    }};
    switch (type.get_kind()) {
    case sema::type_kind::REFERENCE:
    case sema::type_kind::SLICE:     return non_null(0);
    case sema::type_kind::BOOL:      return ranged({.start = 0, .end = 1, .bits = 8});
    case sema::type_kind::ENUM:      {
        const auto en{type.get_data().as_opt<sema::types::enum_t>()};
        return en && en->valid ? ranged(*en->valid) : stdx::none;
    }
    case sema::type_kind::FUNCTION:
        // A generic function's value is its environment, and an erased one's code follows its
        // context
        if (type.is_generic_value()) { return stdx::none; }
        return non_null(sema::is_erased_fn(type) ? layout.ptr_bytes : 0);
    case sema::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<sema::types::array>()}; arr && arr->len > 0) {
            return niche_of(arr->underlying, layout);
        }
        return stdx::none;
    case sema::type_kind::STRUCT: {
        const auto st{type.get_data().as_opt<sema::types::struct_t>()};
        if (!st || st->is_c_abi || st->is_packed) { return stdx::none; }
        field_niches found{layout};
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { return stdx::none; }
            found.add(*st->fields[i], struct_field_align(*st, i, layout), st->valid_of(i));
        }
        return found.best;
    }
    case sema::type_kind::CLOSURE: {
        const auto cl{type.get_data().as_opt<sema::types::closure_t>()};
        if (!cl) { return stdx::none; }
        field_niches found{layout};
        for (const auto& capture : cl->captures) {
            found.add(*capture.storage_type, capture_field_align(capture, layout));
        }
        return found.best;
    }
    case sema::type_kind::UNION: {
        const auto un{type.get_data().as_opt<sema::types::union_t>()};
        if (!un || !is_tagged(*un) || un->is_c_abi) { return stdx::none; }
        // A separate tag spares every value past its last variant
        const auto placed{union_layout_of(*un, layout)};
        if (const auto tag{placed.tag.as_opt<separate_tag>()}) {
            if (un->fields.empty()) { return stdx::none; }
            return ranged({.start = 0, .end = un->fields.size() - 1, .bits = tag->bits});
        }

        // A union that keeps its tag in a niche hands on the values it left over
        const auto filled{placed.tag.as_opt<niche_filled>()};
        const auto left{filled->at.valid.grown(un->fields.size() - 1)};
        if (left.spare() == 0) { return stdx::none; }
        return niche{
            .offset = filled->at.offset, .valid = left, .is_pointer = filled->at.is_pointer};
    }
    default: return stdx::none;
    }
}

auto union_layout_of(const sema::types::union_t& un, const codegen::type_layout& layout)
    -> union_layout {
    PROFILE_FUNCTION();
    ASSERT(is_tagged(un), "Only a tagged union has a tag to place");
    // One variant with data whose niche has a value for each of the others needs no tag
    stdx::opt_size data_variant;
    usize          sized{0};
    for (usize i{0}; i < un.fields.size(); ++i) {
        if (!un.fields[i] || size_of(*un.fields[i], layout) == 0) { continue; }
        data_variant = i;
        ++sized;
    }
    if (sized == 1 && !un.is_c_abi) {
        auto& payload{*un.fields[*data_variant]};
        if (const auto at{niche_of(payload, layout)};
            at && at->valid.spare() >= un.fields.size() - 1) {
            return union_layout{
                .tag   = niche_filled{.data_variant = *data_variant, .at = *at},
                .size  = size_of(payload, layout),
                .align = align_of(payload, layout),
            };
        }
    }

    const auto tag_bits{tag_bits_of(un, layout)};
    const auto tag_bytes{int_abi_bytes(tag_bits)};
    const auto tag_align{int_abi_align(tag_bits, layout)};
    const auto [max_size, max_align]{payload_extent(un, layout)};
    const auto align{std::max(tag_align, max_align)};
    // A union of empty variants is its tag alone
    if (max_size == 0) {
        return union_layout{
            .tag   = separate_tag{.bits = tag_bits, .payload_offset = tag_bytes},
            .size  = tag_bytes,
            .align = align,
        };
    }

    // The payload follows the tag at its own alignment, matching the LLVM lowering
    const auto payload_offset{round_up(tag_bytes, max_align)};
    return union_layout{
        .tag   = separate_tag{.bits = tag_bits, .payload_offset = payload_offset},
        .size  = round_up(payload_offset + max_size, align),
        .align = align,
    };
}

namespace {

// What a frame is laid out as, which its split must have settled first
[[nodiscard]] auto settled_frame(const sema::type& frame) -> const sema::type& {
    const auto settled{sema::frame_layout(frame)};
    ASSERT(settled, "a frame is measured only once its body is split");
    return *settled;
}

} // namespace

auto align_of(const sema::type& type, const codegen::type_layout& layout) -> usize {
    PROFILE_FUNCTION();
    switch (type.get_kind()) {
    case sema::type_kind::FRAME:          return align_of(settled_frame(type), layout);
    case sema::type_kind::INT:            return int_abi_align(sema::int_width(type), layout);
    case sema::type_kind::BOOL:           return 1;
    case sema::type_kind::F16:            return 2;
    case sema::type_kind::F32:            return 4;
    case sema::type_kind::COMPTIME_INT:   return 4; // materializes as i32
    case sema::type_kind::F64:
    case sema::type_kind::COMPTIME_FLOAT: return layout.f64_align; // materializes as f64
    case sema::type_kind::F80:            return layout.f80_align;
    case sema::type_kind::F128:           return 16;
    case sema::type_kind::ISIZE:
    case sema::type_kind::USIZE:
    case sema::type_kind::POINTER:
    case sema::type_kind::REFERENCE:
    case sema::type_kind::FUNCTION:
    case sema::type_kind::SLICE:          return layout.ptr_bytes;
    case sema::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<sema::types::array>()}) {
            return align_of(arr->underlying, layout);
        }
        if (const auto def{type.get_data().as_opt<sema::types::deferred_array>()}) {
            return align_of(def->underlying, layout);
        }
        UNREACHABLE("type_kind::ARRAY associated with improper type");
    case sema::type_kind::VECTOR:
        return layout.vector_align(vector_bits(type.get_data().as<sema::types::vector>(), layout));
    case sema::type_kind::STRUCT:
        if (const auto st{type.get_data().as_opt<sema::types::struct_t>()}) {
            if (st->is_bit_packed()) {
                if (const auto bits{
                        sema::packed_backing_bits(*st, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_align(static_cast<u16>(*bits), layout);
                }
            }
            usize max_align{1};
            for (usize i{0}; i < st->fields.size(); ++i) {
                if (!st->fields[i]) { continue; }
                max_align = std::max(max_align, struct_field_align(*st, i, layout));
            }
            return max_align;
        }
        UNREACHABLE("type_kind::STRUCT associated with improper type");
    case sema::type_kind::UNION:
        if (const auto un{type.get_data().as_opt<sema::types::union_t>()}) {
            if (un->is_bit_packed()) {
                if (const auto bits{sema::packed_union_backing_bits(
                        *un, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_align(static_cast<u16>(*bits), layout);
                }
            }
            return is_tagged(*un) ? union_layout_of(*un, layout).align
                                  : payload_extent(*un, layout).second;
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case sema::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<sema::types::enum_t>()}) {
            return align_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case sema::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<sema::types::closure_t>()}) {
            return std::ranges::fold_left(cl->captures |
                                              std::views::transform([&layout](const auto& c) {
                                                  return capture_field_align(c, layout);
                                              }),
                                          1UZ,
                                          [](usize a, usize b) { return std::max(a, b); });
        }
        UNREACHABLE("type_kind::CLOSURE associated with improper type");
    default: return 1;
    }
}

auto size_of(const sema::type& type, const codegen::type_layout& layout) -> usize {
    PROFILE_FUNCTION();
    switch (type.get_kind()) {
    case sema::type_kind::FRAME:          return size_of(settled_frame(type), layout);
    case sema::type_kind::VOID_:          return 0;
    case sema::type_kind::INT:            return int_abi_bytes(sema::int_width(type));
    case sema::type_kind::BOOL:           return 1;
    case sema::type_kind::F16:            return 2;
    case sema::type_kind::F32:            return 4;
    case sema::type_kind::COMPTIME_INT:   return 4; // materializes as i32
    case sema::type_kind::F64:
    case sema::type_kind::COMPTIME_FLOAT: return 8; // materializes as f64
    case sema::type_kind::F80:            return layout.f80_size;
    case sema::type_kind::F128:           return 16;
    case sema::type_kind::POINTER:
    case sema::type_kind::REFERENCE:      {
        // `&dyn I` / `^dyn I` is a fat `{ data, vtable }` pair, matching its LLVM lowering
        const auto referent{sema::pointee_of(type)};
        const bool is_fat{(referent && referent->get_kind() == sema::type_kind::DYN) ||
                          sema::is_fat_callable(type)};
        return is_fat ? 2 * layout.ptr_bytes : layout.ptr_bytes;
    }
    case sema::type_kind::FUNCTION:
        return sema::is_erased_fn(type) ? 2 * layout.ptr_bytes : layout.ptr_bytes;
    case sema::type_kind::ISIZE:
    case sema::type_kind::USIZE: return layout.ptr_bytes;
    case sema::type_kind::SLICE: return 2 * layout.ptr_bytes;
    case sema::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<sema::types::array>()}) {
            const auto elem_size{size_of(arr->underlying, layout)};
            const auto elem_align{align_of(arr->underlying, layout)};
            const auto elem_stride{elem_align > 0
                                       ? (elem_size + elem_align - 1) / elem_align * elem_align
                                       : elem_size};
            // A sentinel-terminated array stores one extra element for the terminator.
            const auto count{arr->len + (arr->null_terminated ? 1 : 0)};
            return count * (elem_stride == 0 ? elem_size : elem_stride);
        }
        UNREACHABLE("type_kind::ARRAY associated with improper type");
    case sema::type_kind::VECTOR:
        return layout.vector_size(vector_bits(type.get_data().as<sema::types::vector>(), layout));
    case sema::type_kind::STRUCT:
        if (const auto st{type.get_data().as_opt<sema::types::struct_t>()}) {
            if (st->is_bit_packed()) {
                if (const auto bits{
                        sema::packed_backing_bits(*st, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_bytes(static_cast<u16>(*bits));
                }
            }
            usize current_offset{0};
            usize max_align{1};
            for (usize i{0}; i < st->fields.size(); ++i) {
                const auto field{st->fields[i]};
                if (!field) { continue; }
                const auto f_align{struct_field_align(*st, i, layout)};
                max_align = std::max(max_align, f_align);
                if (f_align > 0) {
                    current_offset = (current_offset + f_align - 1) / f_align * f_align;
                }
                current_offset += size_of(*field, layout);
            }

            return max_align > 0 ? (current_offset + max_align - 1) / max_align * max_align
                                 : current_offset;
        }
        UNREACHABLE("type_kind::STRUCT associated with improper type");
    case sema::type_kind::UNION:
        if (const auto un{type.get_data().as_opt<sema::types::union_t>()}) {
            if (un->is_bit_packed()) {
                if (const auto bits{sema::packed_union_backing_bits(
                        *un, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_bytes(static_cast<u16>(*bits));
                }
            }
            if (is_tagged(*un)) { return union_layout_of(*un, layout).size; }
            const auto [max_size, max_align]{payload_extent(*un, layout)};
            return round_up(max_size, max_align);
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case sema::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<sema::types::enum_t>()}) {
            return size_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case sema::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<sema::types::closure_t>()}) {
            usize current_offset{0};
            usize max_align{1};
            for (const auto& capture : cl->captures) {
                const auto c_align{capture_field_align(capture, layout)};
                max_align = std::max(max_align, c_align);
                if (c_align > 0) {
                    current_offset = (current_offset + c_align - 1) / c_align * c_align;
                }
                current_offset += capture_field_size(capture, layout);
            }
            return max_align > 0 ? (current_offset + max_align - 1) / max_align * max_align
                                 : current_offset;
        }
        UNREACHABLE("type_kind::CLOSURE associated with improper type");
    default: return 0;
    }
}

} // namespace ghoti::gir
