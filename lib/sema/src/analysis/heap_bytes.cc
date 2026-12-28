#include "heap_bytes.hh"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "addresses.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/comptime.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "target/info.hh"
#include "types.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// Heap addresses at compile time are a block's serial in the high bits and an offset in the low
constexpr u64 HEAP_ADDRESS_SHIFT{32};

// The cells a byte range overlaps, as indices into the sorted cells
[[nodiscard]] auto overlapping(const std::vector<heap_cell>& cells, u64 byte, u64 size)
    -> std::pair<usize, usize> {
    auto first{static_cast<usize>(std::ranges::lower_bound(cells, byte, {}, &heap_cell::byte) -
                                  cells.begin())};
    if (first > 0 && cells[first - 1].byte + cells[first - 1].size > byte) { --first; }
    auto last{first};
    while (last < cells.size() && cells[last].byte < byte + size) { ++last; }
    return {first, last};
}

} // namespace

auto heap_bytes::view_element(const memory_view& view, u64 i) -> comptime_place {
    if (view.stride == 0) {
        auto element{view.array};
        element.path.emplace_back(comptime_step{static_cast<u32>(view.offset + i), view.elem});
        return element;
    }

    return comptime_place{
        .alloc    = view.array.alloc,
        .path     = {comptime_step{static_cast<u32>(view.offset + (i * view.stride)), view.elem}},
        .borrowed = true,
    };
}

auto heap_bytes::byte_size(const types::type& type) const -> u64 {
    const auto layout{a_.comp_.ctx().target_info.layout};
    return gir::size_of(type, layout);
}

auto heap_bytes::is_byte_block(u32 alloc) -> bool {
    const auto& block{a_.comp_.alloc_at(comptime_place{alloc})};
    return block.heap && block.heap->cells;
}

auto heap_bytes::as_byte_block(const ip::memory_value& memory) -> void {
    const auto block{a_.comp_.alloc_of(memory)};
    if (block && block->heap && !block->type && !block->heap->cells) {
        block->heap->cells.emplace();
    }
}

auto heap_bytes::byte_view(const ip::memory_value& memory, types::type& held)
    -> stdx::option<memory_view> {
    const auto block{a_.comp_.alloc_of(memory)};
    if (!block || !block->heap || !block->heap->cells || !memory.path.empty()) {
        return stdx::none;
    }

    const comptime_place whole{.alloc = memory.alloc, .path = {}, .borrowed = true};
    const bool           is_mutable{!held.is_constant()};
    if (const auto slice{held.get_data().as_opt<types::slice>()}) {
        const auto stride{byte_size(slice->underlying)};
        if (stride == 0) { return stdx::none; }
        return memory_view{.array      = whole,
                           .offset     = memory.offset,
                           .len        = memory.len,
                           .elem       = &slice->underlying,
                           .is_mutable = is_mutable,
                           .stride     = stride};
    }

    const auto pointee{types::pointee_of(held)};
    if (!pointee) { return stdx::none; }
    // A raw pointer's items are what it points to, where a reference to an array views its items
    const auto arr{held.get_kind() == types::type_kind::POINTER
                       ? stdx::none
                       : pointee->get_data().as_opt<types::array>()};
    auto&      elem{arr ? arr->underlying : *pointee};
    const auto stride{byte_size(elem)};
    if (stride == 0 || memory.offset > block->heap->len) { return stdx::none; }
    const auto len{arr ? arr->len.known()
                       : stdx::option<usize>{(block->heap->len - memory.offset) / stride}};
    if (!len) { return stdx::none; }
    return memory_view{.array      = whole,
                       .offset     = memory.offset,
                       .len        = *len,
                       .elem       = &elem,
                       .is_mutable = is_mutable,
                       .stride     = stride};
}

auto heap_bytes::byte_view_of(const operand& held) -> stdx::option<memory_view> {
    const auto& pool{a_.comp_.constants()};
    const auto  index{a_.comptime_value(held)};
    if (!index || pool.is_type(*index)) { return stdx::none; }
    const auto memory{known_as<ip::memory_value>(pool, *index)};
    if (!memory) { return stdx::none; }
    return byte_view(*memory, a_.type_of(held));
}

auto heap_bytes::load_bytes(const comptime_place& p) -> operand {
    a_.comp_.note_read(p);
    const auto& first{p.path.front()};
    auto&       type{*first.type};
    const auto  rest{gsl::span<const comptime_step>{p.path}.subspan(1)};

    // A value stored at the offset in this type is read where it is
    auto&      cells{*a_.comp_.alloc_at(p).heap->cells};
    const auto at{std::ranges::lower_bound(cells, u64{first.index}, {}, &heap_cell::byte)};
    if (at != cells.end() && at->byte == first.index &&
        types::is_same_unqualified(*at->type, type)) {
        return a_.read_node(at->contents, type, rest);
    }

    ASSERT(a_.last_src_, "compile-time memory is read while an instruction is analyzed");
    const auto whole{gather_bytes(p.alloc, first.index, type, *a_.last_src_)};
    if (!whole) {
        return a_.comp_.constants().intern(ip::undefined_value{}, a_.comp_.ctx().get_poison());
    }

    auto  value{*whole};
    auto* container{&type};
    for (const auto& step : rest) {
        value     = a_.contents_element(value, *container, step);
        container = step.type.get();
    }
    return value;
}

auto heap_bytes::store_bytes(const comptime_place& p, ip::index value, const source& src)
    -> result<void> {
    const auto& first{p.path.front()};
    auto&       type{*first.type};
    const auto  rest{gsl::span<const comptime_step>{p.path}.subspan(1)};
    if (rest.empty()) {
        return put_cell(p.alloc, first.index, type, {.whole = value, .parts = {}}, src);
    }

    // A part is stored into a value of the whole type, made from the bytes when there is none
    const auto exact{[&] {
        auto&      cells{*a_.comp_.alloc_at(p).heap->cells};
        const auto at{std::ranges::lower_bound(cells, u64{first.index}, {}, &heap_cell::byte)};
        const bool found{at != cells.end() && at->byte == first.index &&
                         types::is_same_unqualified(*at->type, type)};
        return found ? stdx::option<heap_cell&>{*at} : stdx::none;
    }};
    if (!exact()) {
        const auto whole{TRY(gather_bytes(p.alloc, first.index, type, src))};
        TRY(put_cell(p.alloc, first.index, type, {.whole = whole, .parts = {}}, src));
    }

    return a_.store_contents(exact()->contents, type, rest, value, src);
}

auto heap_bytes::gather_bytes(u32 alloc, u64 byte, types::type& type, const source& src)
    -> result<ip::index> {
    auto&      pool{a_.comp_.constants()};
    auto&      ctx{a_.comp_.ctx()};
    const auto size{byte_size(type)};
    const auto block_len{a_.comp_.alloc_at(comptime_place{alloc}).heap->len};
    if (byte + size > block_len) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("This read of a '{}' runs past the end of its {}-byte "
                                           "compile-time block",
                                           ctx.type_display_name(type),
                                           block_len));
    }

    const auto [first, last]{
        overlapping(*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells, byte, size)};
    if (first == last) { return pool.intern(ip::undefined_value{}, type); }

    const auto mismatch{[&](const types::type& held) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Compile-time memory holding '{}' can't be read as a '{}'",
                        ctx.type_display_name(held),
                        ctx.type_display_name(type)));
    }};
    const auto width{a_.bit_width(type)};
    if (!width) {
        return mismatch(*(*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells)[first].type);
    }

    // Each byte is taken from the value holding it, in the target's byte order
    const bool little{ctx.target_info.facts.endian == "little"};
    const auto shift{[&](u64 at, u64 of) { return 8 * (little ? at : of - 1 - at); }};
    big_int    bits{};
    u64        covered{0};
    for (auto i{first}; i < last; ++i) {
        auto&      cell{(*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells)[i]};
        auto&      held_type{*cell.type};
        const auto cell_byte{cell.byte};
        const auto cell_size{cell.size};
        const auto held{a_.materialize(cell.contents, held_type)};
        if (known_is<ip::undefined_value>(pool, held)) { continue; }
        if (!a_.bit_width(held_type)) { return mismatch(held_type); }

        const auto held_bits{TRY(a_.bits_of(held, held_type, src))};
        for (auto k{std::max(byte, cell_byte)}; k < std::min(byte + size, cell_byte + cell_size);
             ++k) {
            const auto piece{wrap_int(held_bits.shr(shift(k - cell_byte, cell_size)), 8, false)};
            bits = bits | piece.shl(shift(k - byte, size));
            ++covered;
        }
    }

    if (covered != size) { return pool.intern(ip::undefined_value{}, type); }
    return a_.value_of_bits(wrap_int(bits, *width, false), type, src);
}

auto heap_bytes::put_cell(u32               alloc,
                          u64               byte,
                          types::type&      type,
                          comptime_contents contents,
                          const source&     src) -> result<void> {
    auto&      pool{a_.comp_.constants()};
    auto&      ctx{a_.comp_.ctx()};
    const auto size{byte_size(type)};
    const auto block_len{a_.comp_.alloc_at(comptime_place{alloc}).heap->len};
    if (byte + size > block_len) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("This write of a '{}' runs past the end of its {}-byte "
                                           "compile-time block",
                                           ctx.type_display_name(type),
                                           block_len));
    }

    // A value the write only partly covers keeps its other bytes, as bytes
    std::vector<heap_cell> kept;
    auto&                  byte_type{ctx.get_int(8, false)};
    const bool             little{ctx.target_info.facts.endian == "little"};
    const auto [first, last]{
        overlapping(*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells, byte, size)};
    for (auto i{first}; i < last; ++i) {
        auto& cell{(*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells)[i]};
        if (cell.byte >= byte && cell.byte + cell.size <= byte + size) { continue; }

        auto&      held_type{*cell.type};
        const auto cell_byte{cell.byte};
        const auto cell_size{cell.size};
        const auto held{a_.materialize(cell.contents, held_type)};
        if (known_is<ip::undefined_value>(pool, held)) { continue; }
        if (!a_.bit_width(held_type)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("This write of a '{}' overwrites part of a '{}' in "
                                               "compile-time memory",
                                               ctx.type_display_name(type),
                                               ctx.type_display_name(held_type)));
        }

        const auto held_bits{TRY(a_.bits_of(held, held_type, src))};
        for (auto k{cell_byte}; k < cell_byte + cell_size; ++k) {
            if (k >= byte && k < byte + size) { continue; }
            const auto at{k - cell_byte};
            const auto piece{
                wrap_int(held_bits.shr(8 * (little ? at : cell_size - 1 - at)), 8, false)};
            kept.emplace_back<heap_cell>(
                {.byte     = k,
                 .size     = 1,
                 .type     = &byte_type,
                 .contents = {.whole = intern_int(pool, piece, byte_type), .parts = {}}});
        }
    }

    auto& cells{*a_.comp_.alloc_at(comptime_place{alloc}).heap->cells};
    cells.erase(cells.begin() + static_cast<isize>(first),
                cells.begin() + static_cast<isize>(last));
    kept.emplace_back<heap_cell>(
        {.byte = byte, .size = size, .type = &type, .contents = std::move(contents)});
    for (auto& cell : kept) {
        const auto at{std::ranges::lower_bound(cells, cell.byte, {}, &heap_cell::byte)};
        cells.insert(at, std::move(cell));
    }
    return {};
}

auto heap_bytes::copy_cells(const memory_view& into, const memory_view& from, const source& src)
    -> result<bool> {
    if (into.stride == 0 || from.stride == 0) { return false; }
    const auto bytes{into.len * into.stride};
    if (bytes != from.len * from.stride) { return false; }

    // Only whole values copy as they are, so a range that cuts one is copied element by element
    std::vector<heap_cell> copied;
    a_.comp_.note_read(from.array);
    {
        const auto& cells{*a_.comp_.alloc_at(from.array).heap->cells};
        const auto [first, last]{overlapping(cells, from.offset, bytes)};
        for (auto i{first}; i < last; ++i) {
            const auto& cell{cells[i]};
            if (cell.byte < from.offset || cell.byte + cell.size > from.offset + bytes) {
                return false;
            }
            copied.emplace_back(cell);
            copied.back().byte = into.offset + (cell.byte - from.offset);
        }
    }

    TRY(a_.check_store(into.array, src));
    std::erase_if(*a_.comp_.alloc_at(into.array).heap->cells,
                  [&, lo = into.offset](const heap_cell& cell) {
                      return cell.byte >= lo && cell.byte + cell.size <= lo + bytes;
                  });
    for (auto& cell : copied) {
        auto& type{*cell.type};
        TRY(put_cell(into.array.alloc, cell.byte, type, std::move(cell.contents), src));
    }
    a_.comp_.note_store(into.array);
    return true;
}

auto heap_bytes::step_memory(ip::index ptr, const big_int& by, const source& src)
    -> result<stdx::option<ip::index>> {
    auto&      pool{a_.comp_.constants()};
    const auto memory{pool.is_type(ptr) ? stdx::none : known_as<ip::memory_value>(pool, ptr)};
    if (!memory) { return stdx::none; }
    auto&      type{a_.type_of(operand{ptr})};
    const auto pointee{types::pointee_of(type)};
    if (!pointee) { return stdx::none; }

    as_byte_block(*memory);
    const auto block{a_.comp_.alloc_of(*memory)};
    if (!block) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ESCAPING_LOCAL_REFERENCE,
                               "This address refers to a compile-time local that has ended");
    }
    TRY(a_.check_heap_use(*block, src));

    const auto moved{[&](u64 len, u64 at, const big_int& delta) -> result<u64> {
        const auto to{big_int{u128{at}} + delta};
        const auto small{to.to_u128()};
        if (to.is_negative() || !small || *small > len) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_POINTER_OUT_OF_BOUNDS,
                                   fmt::format("This moves a compile-time pointer outside its "
                                               "memory, to {} of {}",
                                               to.to_string(),
                                               len));
        }
        return static_cast<u64>(*small);
    }};

    // A byte-addressed block moves by whole pointees, anywhere from its start to its end
    if (block->heap && block->heap->cells && memory->path.empty()) {
        const auto size{big_int{u128{byte_size(*pointee)}}};
        auto       stepped{*memory};
        stepped.offset = TRY(moved(block->heap->len, memory->offset, by * size));
        return stdx::option<ip::index>{pool.intern(std::move(stepped), type)};
    }

    if (memory->is_recast) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            "A compile-time pointer cast to another type can't be moved; cast it "
            "back to the type its memory has first");
    }

    // An element of an array moves to its neighbors, up to one past the last
    const auto at{a_.named_place(*memory)};
    if (!at || at->path.empty()) { return stdx::none; }
    auto&      parent{at->path.size() > 1 ? *at->path[at->path.size() - 2].type : *block->type};
    const auto arr{parent.get_data().as_opt<types::array>()};
    if (!arr) {
        if (by.is_zero()) { return stdx::option<ip::index>{ptr}; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "This compile-time pointer points at one value, so it can't move");
    }

    auto stepped{*memory};
    stepped.path.back() = static_cast<u32>(
        TRY(moved(TRY(analyzer::known_length(arr->len)), memory->path.back(), by)));
    return stdx::option<ip::index>{pool.intern(std::move(stepped), type)};
}

auto heap_bytes::heap_address(const ip::memory_value& memory) -> stdx::option<u64> {
    const auto block{a_.comp_.alloc_of(memory)};
    if (!block || !block->heap) { return stdx::none; }
    const auto base{(block->serial + 1) << HEAP_ADDRESS_SHIFT};
    if (block->heap->cells) {
        if (!memory.path.empty()) { return stdx::none; }
        return base + memory.offset;
    }

    const auto arr{block->type ? block->type->get_data().as_opt<types::array>() : stdx::none};
    if (memory.path.empty()) { return base; }
    if (!arr || memory.path.size() != 1 || memory.is_recast) { return stdx::none; }
    return base + (memory.path.front() * byte_size(arr->underlying));
}

auto heap_bytes::check_in_bounds(const comptime_place& p, const source& src) -> result<void> {
    const auto past_end{[&] {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "This compile-time pointer is past the end of its memory");
    }};
    auto&      alloc{a_.comp_.alloc_at(p)};
    if (alloc.heap && alloc.heap->cells) {
        const auto& first{p.path.front()};
        if (first.index + byte_size(*first.type) > alloc.heap->len) { return past_end(); }
        return {};
    }

    auto container{alloc.type};
    for (const auto& step : p.path) {
        if (!container) { break; }
        if (const auto arr{container->get_data().as_opt<types::array>()};
            arr && step.index >= arr->len.known().value_or(0)) {
            return past_end();
        }
        container.emplace(*step.type);
    }
    return {};
}

auto heap_bytes::frozen_bytes(u32 alloc, frozen_values& done, const source& src)
    -> result<std::string> {
    const comptime_place p{alloc};
    auto&                pool{a_.comp_.constants()};
    auto&                ctx{a_.comp_.ctx()};
    auto&                byte_type{ctx.get_int(8, false)};
    const auto           block_len{a_.comp_.alloc_at(p).heap->len};

    // Named before its values are frozen, so a block that reaches itself ends there
    auto name{a_.comp_.literal_global_name("comptime_heap")};
    a_.comp_.note_probe_write(p.alloc);
    a_.comp_.alloc_at(p).heap->frozen = name;
    a_.comp_.note_frozen_block(name, alloc);

    // The layout comes first, so a block holding its own addresses finds their fields
    std::vector<frozen_field> layout;
    const auto                gap{[&](u64 byte, u64 size) {
        auto& bytes{
            ctx.get_array(types::mut::CONSTANT, false, static_cast<usize>(size), byte_type)};
        layout.emplace_back<frozen_field>(
            {.byte = byte, .size = size, .type = &bytes, .cell = false});
    }};
    u64                       at{0};
    for (const auto& cell : *a_.comp_.alloc_at(p).heap->cells) {
        if (cell.byte > at) { gap(at, cell.byte - at); }
        layout.emplace_back<frozen_field>(
            {.byte = cell.byte, .size = cell.size, .type = cell.type, .cell = true});
        at = cell.byte + cell.size;
    }

    // The last field reaches the block's end, so an address one past it has a place too
    gap(at, block_len - at);

    // A value off its natural alignment would move once laid out as a field
    std::vector<gsl::not_null<types::type*>> fields;
    fields.reserve(layout.size());
    for (const auto& field : layout) { fields.emplace_back(field.type); }
    auto&       type{*TRY(type_checks{a_}.tuple_type(fields, true, src))};
    const auto& st{type.get_data().as<types::struct_t>()};
    const auto  offsets{gir::struct_field_offsets(st, ctx.target_info.layout)};
    for (usize i{0}; i < layout.size(); ++i) {
        if (offsets[i] == layout[i].byte) { continue; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_MISALIGNED_VALUE,
                               fmt::format("A '{}' at byte {} of compile-time memory isn't aligned "
                                           "for its type, so the memory can't become a global",
                                           ctx.type_display_name(*fields[i]),
                                           layout[i].byte));
    }
    a_.comp_.alloc_at(p).heap->frozen_fields = std::move(layout);

    std::vector<stdx::option<ip::index>> values;
    usize                                cell_index{0};
    for (usize i{0}; i < a_.comp_.alloc_at(p).heap->frozen_fields.size(); ++i) {
        const auto field{a_.comp_.alloc_at(p).heap->frozen_fields[i]};
        if (!field.cell) {
            values.emplace_back(pool.intern(ip::undefined_value{}, *field.type));
            continue;
        }

        auto&      cell{(*a_.comp_.alloc_at(p).heap->cells)[cell_index++]};
        const auto held{a_.materialize(cell.contents, *field.type)};
        const auto frozen{TRY(a_.freeze_value(held, done, src))};
        a_.comp_.alloc_at(p).heap->frozen_fields[i].value = frozen;
        values.emplace_back(frozen);
    }

    auto& global{a_.comp_.gir().add_global(name, type, true, stdx::none, gir::linkage::INTERNAL)};
    global.const_init.emplace(pool.intern(ip::aggregate_value{std::move(values)}, type));
    global.alignment = types::make_alignment(a_.comp_.alloc_at(p).heap->alignment);
    return name;
}

auto heap_bytes::frozen_byte_address(const ip::memory_value& memory,
                                     types::type&            type,
                                     const std::string&      symbol,
                                     const source&           src) -> result<ip::index> {
    const auto& fields{a_.comp_.alloc_of(memory)->heap->frozen_fields};
    const auto  after{std::ranges::upper_bound(fields, memory.offset, {}, &frozen_field::byte)};
    ASSERT(after != fields.begin(), "a frozen block's first field starts at its first byte");
    const auto& field{*(after - 1)};
    const auto  index{static_cast<u64>((after - 1) - fields.begin())};

    // A value is reached by its field, and bytes between values as elements of theirs
    std::vector<u64> path{index};
    if (field.cell) {
        if (memory.offset != field.byte) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   "An address inside a value of compile-time memory can't become "
                                   "part of a global");
        }
        path.insert(path.end(), memory.path.begin(), memory.path.end());
    } else {
        path.emplace_back(memory.offset - field.byte);
    }

    // What it points at, from the frozen values, so compile-time code still reads through it
    const bool             slice{type.get_kind() == types::type_kind::SLICE};
    const auto             elem{slice ? element_type_of(type) : types::pointee_of(type)};
    std::vector<ip::index> pointee;
    if (elem && memory.path.empty()) {
        // Values of one type laid end to end, read as the element type when it differs
        const auto stride{byte_size(*elem)};
        for (auto at{after - 1}; at != fields.end() && stride != 0; ++at) {
            const bool next{at->byte == memory.offset + (pointee.size() * stride)};
            const bool same{pointee.empty() || types::is_same_unqualified(*at->type, *field.type)};
            if (!at->cell || !next || !at->value || at->size != stride || !same) { break; }
            pointee.emplace_back(*at->value);
            if (slice && pointee.size() == memory.len) { break; }
        }

        const auto& pool{a_.comp_.constants()};
        if (!pointee.empty()) {
            auto& pointer{a_.comp_.ctx().get_slot_pointer(types::mut::CONSTANT, *elem)};
            const ip::address_value held{.symbol = {}, .pointee = std::move(pointee)};
            pointee = TRY(addresses{a_}.recast_address(held, pointer, src)).pointee;
        }
        const bool typed{pointee.empty() ||
                         types::is_same_unqualified(*pool.value_at(pointee.front()).type, *elem)};
        if (!typed || (slice && pointee.size() != memory.len)) { pointee.clear(); }
    } else if (field.cell && field.value) {
        // A part of a value is found by its path through the value
        const auto& pool{a_.comp_.constants()};
        auto        reached{stdx::option<ip::index>{*field.value}};
        for (const auto step : memory.path) {
            const auto agg{reached ? known_as<ip::aggregate_value>(pool, *reached) : stdx::none};
            reached = agg && step < agg->elements.size() ? agg->elements[step] : stdx::none;
        }
        if (reached) { pointee.emplace_back(*reached); }
    }

    return a_.comp_.constants().intern(
        ip::address_value{.symbol  = symbol,
                          .pointee = std::move(pointee),
                          .path    = std::move(path),
                          .len     = slice ? stdx::option<u64>{memory.len} : stdx::none},
        type);
}

} // namespace ghoti::sema::analysis
