#include "target/layout.hh"
#include "gir/layout.hh"

#include <algorithm>
#include <bit>
#include <functional>
#include <numeric>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "types/valid_range.hh"
#include "types/vectors.hh"

namespace ghoti::gir {

namespace {

// Integers wider than 32 bits take the target's 64-bit or, past 64 bits, its 128-bit alignment
[[nodiscard]] auto int_abi_align(u16 bits, const target::type_layout& layout) -> usize {
    if (bits > 64) { return layout.i128_align; }
    if (bits > 32) { return layout.i64_align; }
    return std::max<usize>(std::bit_ceil((static_cast<usize>(bits) + 7) / 8), 1);
}

// An integer's bytes rounded up to its alignment, as LLVM allocates it: an `i300` takes 48, not 64
[[nodiscard]] auto int_abi_bytes(u16 bits, const target::type_layout& layout) -> usize {
    if (bits == 0) { return 0; }
    const auto align{int_abi_align(bits, layout)};
    return ((static_cast<usize>(bits) + 7) / 8 + align - 1) / align * align;
}

[[nodiscard]] auto is_tagged(const types::union_t& un) -> bool {
    return !un.is_untagged && !un.is_bit_packed();
}

// The widest and the most aligned payload, ignoring the tag
[[nodiscard]] auto payload_extent(const types::union_t& un, const target::type_layout& layout)
    -> std::pair<usize, usize> {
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
[[nodiscard]] auto tag_bits_of(const types::union_t& un, const target::type_layout& layout) -> u16 {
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

[[nodiscard]] auto capture_field_align(const types::closure_capture& capture,
                                       const target::type_layout&    layout) -> usize {
    return align_of(*capture.storage_type, layout);
}

[[nodiscard]] auto capture_field_size(const types::closure_capture& capture,
                                      const target::type_layout&    layout) -> usize {
    return size_of(*capture.storage_type, layout);
}

[[nodiscard]] auto vector_bits(const types::vector& vec, const target::type_layout& layout) -> u64 {
    return types::vector_bits(vec, static_cast<u32>(layout.ptr_bytes) * 8);
}

// A seed for one aggregate's shuffle, mixing the layout seed with what identifies the aggregate
[[nodiscard]] constexpr auto mix(u64 seed, u64 value) noexcept -> u64 {
    u64 z{seed ^ (value + 0x9E3779B97F4A7C15ULL + (seed << 6U) + (seed >> 2U))};
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
}

[[nodiscard]] auto name_hash(std::string_view name) noexcept -> u64 {
    u64 hash{0xCBF29CE484222325ULL};
    for (const auto c : name) { hash = (hash ^ static_cast<u8>(c)) * 0x100000001B3ULL; }
    return hash;
}

// Field indices in memory order: by alignment, or shuffled from a seed, where `reorder` allows
[[nodiscard]] auto memory_order(gsl::span<const usize> aligns,
                                bool                   reorder,
                                stdx::option<u64>      shuffle = stdx::none) -> std::vector<usize> {
    std::vector<usize> order(aligns.size());
    std::iota(order.begin(), order.end(), usize{0});
    if (!reorder) { return order; }
    if (!shuffle) {
        std::ranges::stable_sort(order, std::greater{}, [&](usize i) { return aligns[i]; });
        return order;
    }
    u64 state{*shuffle};
    for (usize i{order.size()}; i > 1; --i) {
        state = mix(state, i);
        std::swap(order[i - 1], order[state % i]);
    }
    return order;
}

// The shuffle seed for an aggregate whose fields are `names` and `aligns`, when layouts are random
[[nodiscard]] auto shuffle_seed(const target::type_layout& layout,
                                gsl::span<const usize>     aligns,
                                const auto&                name_at) -> stdx::option<u64> {
    if (!layout.layout_seed) { return stdx::none; }
    u64 seed{mix(*layout.layout_seed, aligns.size())};
    for (usize i{0}; i < aligns.size(); ++i) {
        seed = mix(mix(seed, aligns[i]), name_hash(name_at(i)));
    }
    return seed;
}

// Each field's offset, by declaration index, placing them one after another in `order`
[[nodiscard]] auto place_in_order(gsl::span<const usize> order,
                                  gsl::span<const usize> aligns,
                                  const auto&            size_at) -> std::vector<usize> {
    std::vector<usize> offsets(aligns.size(), 0);
    usize              end{0};
    for (const auto i : order) {
        if (aligns[i] == 0) {
            offsets[i] = end;
            continue;
        }
        offsets[i] = round_up(end, aligns[i]);
        end        = offsets[i] + size_at(i);
    }
    return offsets;
}

// Looks at an aggregate's fields, keeping the niche with the most spare values
struct field_niches {
    explicit field_niches(const target::type_layout& target) : layout{target} {}

    // `valid` is what a field with `@[excludes(...)]` may hold
    auto add(const types::type&               field,
             usize                            offset,
             stdx::option<types::valid_range> valid = stdx::none) -> void {
        const auto found{
            valid ? stdx::option<niche>{niche{.offset = 0, .valid = *valid, .is_pointer = false}}
                  : niche_of(field, layout)};
        if (found && (!best || found->valid.spare() > best->valid.spare())) {
            best = niche{.offset     = offset + found->offset,
                         .valid      = found->valid,
                         .is_pointer = found->is_pointer};
        }
    }

    const target::type_layout&  layout;
    stdx::option<niche>         best{};
};

} // namespace

auto struct_field_align(const types::struct_t& st, usize idx, const target::type_layout& layout)
    -> usize {
    // An `extern packed` field sits wherever the last ends, as under C's `packed` attribute
    const auto natural{st.is_packed && st.is_c_abi ? usize{1} : align_of(*st.fields[idx], layout)};
    return std::max(natural,
                    static_cast<usize>(types::to_bytes_or_zero(st.explicit_field_alignment(idx))));
}

auto reorders_fields(const types::struct_t& st) noexcept -> bool {
    return !st.is_c_abi && !st.is_packed && !st.is_declared_order;
}

auto struct_field_offsets(const types::struct_t& st, const target::type_layout& layout)
    -> std::vector<usize> {
    std::vector<usize> aligns(st.fields.size(), 0);
    for (usize i{0}; i < st.fields.size(); ++i) {
        if (st.fields[i]) { aligns[i] = std::max<usize>(struct_field_align(st, i, layout), 1); }
    }
    const auto shuffle{shuffle_seed(layout, aligns, [&](usize i) -> std::string_view {
        return i < st.field_names.size() ? st.field_names[i] : std::string_view{};
    })};
    const auto order{memory_order(aligns, reorders_fields(st), shuffle)};
    return place_in_order(order, aligns, [&](usize i) { return size_of(*st.fields[i], layout); });
}

auto struct_field_offset(const types::struct_t& st, usize idx, const target::type_layout& layout)
    -> usize {
    return struct_field_offsets(st, layout)[idx];
}

auto closure_capture_offsets(const types::closure_t& closure, const target::type_layout& layout)
    -> std::vector<usize> {
    std::vector<usize> aligns;
    aligns.reserve(closure.captures.size());
    for (const auto& capture : closure.captures) {
        aligns.emplace_back(std::max<usize>(capture_field_align(capture, layout), 1));
    }
    const auto shuffle{shuffle_seed(
        layout, aligns, [&](usize i) -> std::string_view { return closure.captures[i].name; })};
    return place_in_order(memory_order(aligns, true, shuffle), aligns, [&](usize i) {
        return capture_field_size(closure.captures[i], layout);
    });
}

auto closure_capture_offset(const types::closure_t&    closure,
                            usize                      idx,
                            const target::type_layout& layout) -> usize {
    return closure_capture_offsets(closure, layout)[idx];
}

auto niche_of(const types::type& type, const target::type_layout& layout) -> stdx::option<niche> {
    PROFILE_FUNCTION();
    const auto ptr_bits{static_cast<u16>(layout.ptr_bytes * 8)};
    // A pointer that is never null spares the one value 0
    const auto non_null{[&](usize offset) {
        types::valid_range valid{.start = 1, .end = 0, .bits = ptr_bits};
        valid.end = valid.mask();
        return niche{.offset = offset, .valid = valid, .is_pointer = true};
    }};
    // An integer scalar at the start of the type
    const auto ranged{[](types::valid_range valid) -> stdx::option<niche> {
        if (valid.spare() == 0) { return stdx::none; }
        return niche{.offset = 0, .valid = valid, .is_pointer = false};
    }};
    switch (type.get_kind()) {
    case types::type_kind::REFERENCE:
    case types::type_kind::SLICE:     return non_null(0);
    case types::type_kind::BOOL:      return ranged({.start = 0, .end = 1, .bits = 8});
    case types::type_kind::ENUM:      {
        const auto en{type.get_data().as_opt<types::enum_t>()};
        return en && en->valid ? ranged(*en->valid) : stdx::none;
    }
    case types::type_kind::FUNCTION:
        // A generic function's value is its environment, and an erased one's code follows its
        // context
        if (type.is_generic_value()) { return stdx::none; }
        return non_null(types::is_erased_fn(type) ? layout.ptr_bytes : 0);
    case types::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<types::array>()}; arr && arr->len > 0) {
            return niche_of(arr->underlying, layout);
        }
        return stdx::none;
    case types::type_kind::STRUCT: {
        const auto st{type.get_data().as_opt<types::struct_t>()};
        if (!st || st->is_c_abi || st->is_packed) { return stdx::none; }
        field_niches found{layout};
        const auto   offsets{struct_field_offsets(*st, layout)};
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { return stdx::none; }
            found.add(*st->fields[i], offsets[i], st->valid_of(i));
        }
        return found.best;
    }
    case types::type_kind::CLOSURE: {
        const auto cl{type.get_data().as_opt<types::closure_t>()};
        if (!cl) { return stdx::none; }
        field_niches found{layout};
        const auto   offsets{closure_capture_offsets(*cl, layout)};
        for (usize i{0}; i < cl->captures.size(); ++i) {
            found.add(*cl->captures[i].storage_type, offsets[i]);
        }
        return found.best;
    }
    case types::type_kind::UNION: {
        const auto un{type.get_data().as_opt<types::union_t>()};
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

auto union_layout_of(const types::union_t& un, const target::type_layout& layout) -> union_layout {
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
    const auto tag_bytes{int_abi_bytes(tag_bits, layout)};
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
[[nodiscard]] auto settled_frame(const types::type& frame) -> const types::type& {
    const auto settled{types::frame_layout(frame)};
    ASSERT(settled, "a frame is measured only once its body is split");
    return *settled;
}

} // namespace

auto align_of(const types::type& type, const target::type_layout& layout) -> usize {
    PROFILE_FUNCTION();
    switch (type.get_kind()) {
    case types::type_kind::FRAME:          return align_of(settled_frame(type), layout);
    case types::type_kind::INT:            return int_abi_align(types::int_width(type), layout);
    case types::type_kind::BOOL:           return 1;
    case types::type_kind::F16:            return 2;
    case types::type_kind::F32:            return 4;
    case types::type_kind::COMPTIME_INT:   return 4; // materializes as i32
    case types::type_kind::F64:
    case types::type_kind::COMPTIME_FLOAT: return layout.f64_align; // materializes as f64
    case types::type_kind::F80:            return layout.f80_align;
    case types::type_kind::F128:           return 16;
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE:
    case types::type_kind::POINTER:
    case types::type_kind::REFERENCE:
    case types::type_kind::FUNCTION:
    case types::type_kind::SLICE:          return layout.ptr_bytes;
    case types::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<types::array>()}) {
            return align_of(arr->underlying, layout);
        }
        if (const auto def{type.get_data().as_opt<types::deferred_array>()}) {
            return align_of(def->underlying, layout);
        }
        UNREACHABLE("type_kind::ARRAY associated with improper type");
    case types::type_kind::VECTOR:
        return layout.vector_align(vector_bits(type.get_data().as<types::vector>(), layout));
    case types::type_kind::STRUCT:
        if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
            if (st->is_bit_packed()) {
                if (const auto bits{
                        types::packed_backing_bits(*st, static_cast<u32>(layout.ptr_bytes) * 8)}) {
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
    case types::type_kind::UNION:
        if (const auto un{type.get_data().as_opt<types::union_t>()}) {
            if (un->is_bit_packed()) {
                if (const auto bits{types::packed_union_backing_bits(
                        *un, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_align(static_cast<u16>(*bits), layout);
                }
            }
            return is_tagged(*un) ? union_layout_of(*un, layout).align
                                  : payload_extent(*un, layout).second;
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case types::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
            return align_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case types::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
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

auto size_of(const types::type& type, const target::type_layout& layout) -> usize {
    PROFILE_FUNCTION();
    switch (type.get_kind()) {
    case types::type_kind::FRAME:          return size_of(settled_frame(type), layout);
    case types::type_kind::VOID_:          return 0;
    case types::type_kind::INT:            return int_abi_bytes(types::int_width(type), layout);
    case types::type_kind::BOOL:           return 1;
    case types::type_kind::F16:            return 2;
    case types::type_kind::F32:            return 4;
    case types::type_kind::COMPTIME_INT:   return 4; // materializes as i32
    case types::type_kind::F64:
    case types::type_kind::COMPTIME_FLOAT: return 8; // materializes as f64
    case types::type_kind::F80:            return layout.f80_size;
    case types::type_kind::F128:           return 16;
    case types::type_kind::POINTER:
    case types::type_kind::REFERENCE:      {
        // `&dyn I` / `^dyn I` is a fat `{ data, vtable }` pair, matching its LLVM lowering
        const auto referent{types::pointee_of(type)};
        const bool is_fat{(referent && referent->get_kind() == types::type_kind::DYN) ||
                          types::is_fat_callable(type)};
        return is_fat ? 2 * layout.ptr_bytes : layout.ptr_bytes;
    }
    case types::type_kind::FUNCTION:
        return types::is_erased_fn(type) ? 2 * layout.ptr_bytes : layout.ptr_bytes;
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE: return layout.ptr_bytes;
    case types::type_kind::SLICE: return 2 * layout.ptr_bytes;
    case types::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<types::array>()}) {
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
    case types::type_kind::VECTOR:
        return layout.vector_size(vector_bits(type.get_data().as<types::vector>(), layout));
    case types::type_kind::STRUCT:
        if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
            if (st->is_bit_packed()) {
                if (const auto bits{
                        types::packed_backing_bits(*st, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_bytes(static_cast<u16>(*bits), layout);
                }
            }
            const auto offsets{struct_field_offsets(*st, layout)};
            usize      end{0};
            usize      max_align{1};
            for (usize i{0}; i < st->fields.size(); ++i) {
                const auto field{st->fields[i]};
                if (!field) { continue; }
                max_align = std::max(max_align, struct_field_align(*st, i, layout));
                end       = std::max(end, offsets[i] + size_of(*field, layout));
            }
            return round_up(end, max_align);
        }
        UNREACHABLE("type_kind::STRUCT associated with improper type");
    case types::type_kind::UNION:
        if (const auto un{type.get_data().as_opt<types::union_t>()}) {
            if (un->is_bit_packed()) {
                if (const auto bits{types::packed_union_backing_bits(
                        *un, static_cast<u32>(layout.ptr_bytes) * 8)}) {
                    return int_abi_bytes(static_cast<u16>(*bits), layout);
                }
            }
            if (is_tagged(*un)) { return union_layout_of(*un, layout).size; }
            const auto [max_size, max_align]{payload_extent(*un, layout)};
            return round_up(max_size, max_align);
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case types::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
            return size_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case types::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
            const auto offsets{closure_capture_offsets(*cl, layout)};
            usize      end{0};
            usize      max_align{1};
            for (usize i{0}; i < cl->captures.size(); ++i) {
                max_align = std::max(max_align, capture_field_align(cl->captures[i], layout));
                end       = std::max(end, offsets[i] + capture_field_size(cl->captures[i], layout));
            }
            return round_up(end, max_align);
        }
        UNREACHABLE("type_kind::CLOSURE associated with improper type");
    default: return 0;
    }
}

} // namespace ghoti::gir
