#include "gir/layout.hh"

#include <algorithm>
#include <bit>
#include <functional>
#include <numeric>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "support/string_utils.hh"
#include "target/layout.hh"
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
    return (((static_cast<usize>(bits) + 7) / 8) + align - 1) / align * align;
}

[[nodiscard]] auto is_tagged(const types::union_t& un) -> bool {
    return !un.is_untagged && !un.is_bit_packed();
}

// A type's size, alignment and niche, measured together so nothing inside it is measured twice
struct extent {
    usize               size;
    usize               align;
    stdx::option<niche> spare;
};

// One measurement, which keeps the extent of each aggregate it meets for the next time
struct measurement {
    const target::type_layout&                                              layout;
    ankerl::unordered_dense::map<gsl::not_null<const types::type*>, extent> known{};
};

[[nodiscard]] auto extent_of(const types::type& type, measurement& m) -> extent;

// What a frame is laid out as, which its split must have settled first
[[nodiscard]] auto settled_frame(const types::type& frame) -> const types::type& {
    const auto settled{types::frame_layout(frame)};
    ASSERT(settled, "a frame is measured only once its body is split");
    return *settled;
}

// Each field's extent, none for one whose type is still being resolved
[[nodiscard]] auto field_extents(gsl::span<const stdx::option<types::type&>> fields, measurement& m)
    -> std::vector<stdx::option<extent>> {
    std::vector<stdx::option<extent>> extents;
    extents.reserve(fields.size());
    for (const auto field : fields) {
        extents.emplace_back(field ? stdx::option<extent>{extent_of(*field, m)} : stdx::none);
    }
    return extents;
}

// The widest and the most aligned payload, ignoring the tag
[[nodiscard]] auto payload_extent(const types::union_t&                 un,
                                  gsl::span<const stdx::option<extent>> payloads)
    -> std::pair<usize, usize> {
    usize max_size{0};
    usize max_align{1};
    for (const auto& payload : payloads) {
        if (!payload) { continue; }
        // An `extern packed` union is aligned to one byte whatever it holds, as its struct is
        if (!(un.is_packed && un.is_c_abi)) { max_align = std::max(max_align, payload->align); }
        max_size = std::max(max_size, payload->size);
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

// Field indices in memory order: by alignment, or shuffled from a seed, where `reorder` allows
[[nodiscard]] auto memory_order(gsl::span<const usize> aligns,
                                bool                   reorder,
                                stdx::option<u64>      shuffle = stdx::none) -> std::vector<usize> {
    std::vector<usize> order(aligns.size());
    std::ranges::iota(order, usize{0});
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
        seed = mix(mix(seed, aligns[i]), string_utils::digest::of(name_at(i)));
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

// A struct's fields or a closure's captures in memory
struct record_layout {
    std::vector<usize>  offsets; // by declaration index
    usize               size;
    usize               align;
    stdx::option<niche> spare; // the field niche with the most spare values
};

struct record_field {
    usize               size{0};
    usize               align{0}; // 0 for a field whose type is still being resolved
    stdx::option<niche> spare;
};

[[nodiscard]] auto place_record(gsl::span<const record_field> fields,
                                bool                          reorder,
                                const target::type_layout&    layout,
                                const auto&                   name_at) -> record_layout {
    std::vector<usize> aligns;
    aligns.reserve(fields.size());
    for (const auto& field : fields) { aligns.emplace_back(field.align); }
    const auto order{memory_order(aligns, reorder, shuffle_seed(layout, aligns, name_at))};

    record_layout placed{.offsets =
                             place_in_order(order, aligns, [&](usize i) { return fields[i].size; }),
                         .size  = 0,
                         .align = 1,
                         .spare = stdx::none};
    for (usize i{0}; i < fields.size(); ++i) {
        placed.align = std::max(placed.align, fields[i].align);
        placed.size  = std::max(placed.size, placed.offsets[i] + fields[i].size);
        const auto& found{fields[i].spare};
        if (found && (!placed.spare || found->valid.spare() > placed.spare->valid.spare())) {
            placed.spare = niche{.offset     = placed.offsets[i] + found->offset,
                                 .valid      = found->valid,
                                 .is_pointer = found->is_pointer};
        }
    }
    placed.size = round_up(placed.size, placed.align);
    return placed;
}

// The alignment field `idx` is placed at, given its type's own
[[nodiscard]] auto placed_align(const types::struct_t& st, usize idx, usize natural) -> usize {
    // An `extern packed` field sits wherever the last ends, as under C's `packed` attribute
    return std::max(st.is_packed && st.is_c_abi ? usize{1} : natural,
                    static_cast<usize>(types::to_bytes_or_zero(st.explicit_field_alignment(idx))));
}

[[nodiscard]] auto place_struct(const types::struct_t& st, measurement& m) -> record_layout {
    const auto                extents{field_extents(st.fields, m)};
    std::vector<record_field> fields(extents.size());
    for (usize i{0}; i < extents.size(); ++i) {
        if (!extents[i]) { continue; }
        // `valid` is what a field with `@[excludes(...)]` may hold
        const auto valid{st.valid_of(i)};
        fields[i] = record_field{
            .size  = extents[i]->size,
            .align = std::max<usize>(placed_align(st, i, extents[i]->align), 1),
            .spare =
                valid
                    ? stdx::option<niche>{niche{.offset = 0, .valid = *valid, .is_pointer = false}}
                    : extents[i]->spare,
        };
    }
    auto placed{
        place_record(fields, reorders_fields(st), m.layout, [&](usize i) -> std::string_view {
            return i < st.field_names.size() ? st.field_names[i] : std::string_view{};
        })};

    const bool is_resolved{std::ranges::all_of(st.fields, [](const auto f) { return !!f; })};
    if (st.is_c_abi || st.is_packed || !is_resolved) { placed.spare = stdx::none; }
    return placed;
}

[[nodiscard]] auto place_closure(const types::closure_t& closure, measurement& m) -> record_layout {
    std::vector<record_field> fields;
    fields.reserve(closure.captures.size());
    for (const auto& capture : closure.captures) {
        const auto measured{extent_of(*capture.storage_type, m)};
        fields.emplace_back<record_field>({.size  = measured.size,
                                           .align = std::max<usize>(measured.align, 1),
                                           .spare = measured.spare});
    }
    return place_record(fields, true, m.layout, [&](usize i) -> std::string_view {
        return closure.captures[i].name;
    });
}

[[nodiscard]] auto place_union(const types::union_t&                 un,
                               gsl::span<const stdx::option<extent>> payloads,
                               const target::type_layout&            layout) -> union_layout {
    // One variant with data whose niche has a value for each of the others needs no tag
    stdx::opt_size data_variant;
    usize          sized{0};
    for (usize i{0}; i < payloads.size(); ++i) {
        if (!payloads[i] || payloads[i]->size == 0) { continue; }
        data_variant = i;
        ++sized;
    }
    if (sized == 1 && !un.is_c_abi) {
        const auto& payload{*payloads[*data_variant]};
        if (payload.spare && payload.spare->valid.spare() >= un.fields.size() - 1) {
            return union_layout{
                .tag   = niche_filled{.data_variant = *data_variant, .at = *payload.spare},
                .size  = payload.size,
                .align = payload.align,
            };
        }
    }

    const auto tag_bits{tag_bits_of(un, layout)};
    const auto tag_bytes{int_abi_bytes(tag_bits, layout)};
    const auto tag_align{int_abi_align(tag_bits, layout)};
    const auto [max_size, max_align]{payload_extent(un, payloads)};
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

// An integer scalar at the start of a type, none when every value is taken
[[nodiscard]] auto ranged_niche(types::valid_range valid) -> stdx::option<niche> {
    if (valid.spare() == 0) { return stdx::none; }
    return niche{.offset = 0, .valid = valid, .is_pointer = false};
}

// The values a tagged union laid out as `placed` leaves over
[[nodiscard]] auto union_niche(const types::union_t& un, const union_layout& placed)
    -> stdx::option<niche> {
    if (un.is_c_abi) { return stdx::none; }
    // A separate tag spares every value past its last variant
    if (const auto tag{placed.tag.as_opt<separate_tag>()}) {
        if (un.fields.empty()) { return stdx::none; }
        return ranged_niche({.start = 0, .end = un.fields.size() - 1, .bits = tag->bits});
    }

    // A union that keeps its tag in a niche hands on the values it left over
    const auto filled{placed.tag.as_opt<niche_filled>()};
    const auto left{filled->at.valid.grown(un.fields.size() - 1)};
    if (left.spare() == 0) { return stdx::none; }
    return niche{.offset = filled->at.offset, .valid = left, .is_pointer = filled->at.is_pointer};
}

[[nodiscard]] auto union_extent(const types::union_t& un, measurement& m) -> extent {
    const auto payloads{field_extents(un.fields, m)};
    if (!is_tagged(un)) {
        const auto [max_size, max_align]{payload_extent(un, payloads)};
        return {.size = round_up(max_size, max_align), .align = max_align, .spare = stdx::none};
    }
    const auto placed{place_union(un, payloads, m.layout)};
    return {.size = placed.size, .align = placed.align, .spare = union_niche(un, placed)};
}

// The niche of a type that isn't a struct, a union, a closure or an array of them
[[nodiscard]] auto scalar_niche(const types::type& type, const target::type_layout& layout)
    -> stdx::option<niche> {
    // A pointer that is never null spares the one value 0
    const auto non_null{[&](usize offset) {
        types::valid_range valid{
            .start = 1, .end = 0, .bits = static_cast<u16>(layout.ptr_bytes * 8)};
        valid.end = valid.mask();
        return niche{.offset = offset, .valid = valid, .is_pointer = true};
    }};
    switch (type.get_kind()) {
    case types::type_kind::REFERENCE:
    case types::type_kind::SLICE:     return non_null(0);
    case types::type_kind::BOOL:      return ranged_niche({.start = 0, .end = 1, .bits = 8});
    case types::type_kind::ENUM:      {
        const auto en{type.get_data().as_opt<types::enum_t>()};
        return en && en->valid ? ranged_niche(*en->valid) : stdx::none;
    }
    case types::type_kind::FUNCTION:
        // A generic function's value is its environment, an erased one's code follows its context
        if (type.is_generic_value()) { return stdx::none; }
        return non_null(types::is_erased_fn(type) ? layout.ptr_bytes : 0);
    default: return stdx::none;
    }
}

[[nodiscard]] auto measure_anew(const types::type& type, measurement& m) -> extent {
    switch (type.get_kind()) {
    case types::type_kind::ARRAY:
        if (const auto arr{type.get_data().as_opt<types::array>()}) {
            const auto elem{extent_of(arr->underlying, m)};
            // An unknown length, in a body nothing emits, is measured as one element
            const auto len{arr->len.known().value_or(1)};

            // A sentinel-terminated array stores one extra element for the terminator.
            const auto count{len + (arr->null_terminated ? 1 : 0)};
            return {.size  = count * round_up(elem.size, elem.align),
                    .align = elem.align,
                    .spare = len > 0 ? elem.spare : stdx::none};
        }
        break;
    case types::type_kind::STRUCT:
        if (const auto st{type.get_data().as_opt<types::struct_t>()}; st && !st->is_bit_packed()) {
            const auto placed{place_struct(*st, m)};
            return {.size = placed.size, .align = placed.align, .spare = placed.spare};
        }
        break;
    case types::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
            const auto placed{place_closure(*cl, m)};
            return {.size = placed.size, .align = placed.align, .spare = placed.spare};
        }
        break;
    case types::type_kind::UNION:
        if (const auto un{type.get_data().as_opt<types::union_t>()}; un && !un->is_bit_packed()) {
            return union_extent(*un, m);
        }
        break;
    case types::type_kind::FRAME: {
        const auto held{extent_of(settled_frame(type), m)};
        return {.size = held.size, .align = held.align, .spare = stdx::none};
    }
    default: break;
    }
    return {.size  = size_of(type, m.layout),
            .align = align_of(type, m.layout),
            .spare = scalar_niche(type, m.layout)};
}

auto extent_of(const types::type& type, measurement& m) -> extent {
    const auto kind{type.get_kind()};
    const bool holds_types{kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
                           kind == types::type_kind::CLOSURE};
    if (!holds_types) { return measure_anew(type, m); }
    if (const auto found{m.known.find(&type)}; found != m.known.end()) { return found->second; }
    const auto out{measure_anew(type, m)};
    m.known.emplace(&type, out);
    return out;
}

} // namespace

auto struct_field_align(const types::struct_t& st, usize idx, const target::type_layout& layout)
    -> usize {
    return placed_align(st, idx, align_of(*st.fields[idx], layout));
}

auto reorders_fields(const types::struct_t& st) noexcept -> bool {
    return !st.is_c_abi && !st.is_packed && !st.is_declared_order;
}

auto struct_field_offsets(const types::struct_t& st, const target::type_layout& layout)
    -> std::vector<usize> {
    measurement m{layout};
    return place_struct(st, m).offsets;
}

auto struct_field_offset(const types::struct_t& st, usize idx, const target::type_layout& layout)
    -> usize {
    return struct_field_offsets(st, layout)[idx];
}

auto closure_capture_offsets(const types::closure_t& closure, const target::type_layout& layout)
    -> std::vector<usize> {
    measurement m{layout};
    return place_closure(closure, m).offsets;
}

auto closure_capture_offset(const types::closure_t&    closure,
                            usize                      idx,
                            const target::type_layout& layout) -> usize {
    return closure_capture_offsets(closure, layout)[idx];
}

auto niche_of(const types::type& type, const target::type_layout& layout) -> stdx::option<niche> {
    PROFILE_FINE_FUNCTION();
    switch (type.get_kind()) {
    case types::type_kind::ARRAY:
    case types::type_kind::STRUCT:
    case types::type_kind::CLOSURE:
    case types::type_kind::UNION:   {
        measurement m{layout};
        return extent_of(type, m).spare;
    }
    default: return scalar_niche(type, layout);
    }
}

auto union_layout_of(const types::union_t& un, const target::type_layout& layout) -> union_layout {
    PROFILE_FINE_FUNCTION();
    ASSERT(is_tagged(un), "Only a tagged union has a tag to place");
    measurement m{layout};
    return place_union(un, field_extents(un.fields, m), layout);
}

auto align_of(const types::type& type, const target::type_layout& layout) -> usize {
    PROFILE_FINE_FUNCTION();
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
            measurement m{layout};
            return place_struct(*st, m).align;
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
            measurement m{layout};
            return union_extent(*un, m).align;
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case types::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
            return align_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case types::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
            usize max_align{1};
            for (const auto& capture : cl->captures) {
                max_align = std::max(max_align, align_of(*capture.storage_type, layout));
            }
            return max_align;
        }
        UNREACHABLE("type_kind::CLOSURE associated with improper type");
    default: return 1;
    }
}

auto size_of(const types::type& type, const target::type_layout& layout) -> usize {
    PROFILE_FINE_FUNCTION();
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
        if (type.get_data().is<types::array>()) {
            measurement m{layout};
            return extent_of(type, m).size;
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
            measurement m{layout};
            return place_struct(*st, m).size;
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
            measurement m{layout};
            return union_extent(*un, m).size;
        }
        UNREACHABLE("type_kind::UNION associated with improper type");
    case types::type_kind::ENUM:
        if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
            return size_of(en->underlying, layout);
        }
        UNREACHABLE("type_kind::ENUM associated with improper type");
    case types::type_kind::CLOSURE:
        if (const auto cl{type.get_data().as_opt<types::closure_t>()}) {
            measurement m{layout};
            return place_closure(*cl, m).size;
        }
        UNREACHABLE("type_kind::CLOSURE associated with improper type");
    default: return 0;
    }
}

} // namespace ghoti::gir
