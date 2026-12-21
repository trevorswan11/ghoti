#include "addresses.hh"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/gir/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/target/triple.hh"
#include "compiler/types/conversions.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/kinds.hh"
#include "compiler/types/type.hh"
#include "heap_bytes.hh"
#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

auto addresses::address_elements(const ip::address_value& address, const types::type& want)
    -> std::vector<ip::index> {
    auto& pool{a_.comp_.constants()};
    if (address.pointee.size() != 1) { return address.pointee; }

    // A whole array read as one of its elements is the elements, one after another
    const auto front{address.pointee.front()};
    auto&      held{*pool.value_at(front).type};
    const auto arr{held.get_data().as_opt<types::array>()};
    if (!arr || types::is_same_unqualified(held, want)) { return address.pointee; }

    std::vector<ip::index> elements;
    const auto             data{pool.value_at(front).data};
    for (usize i{0}; i < arr->len; ++i) {
        stdx::option<ip::index> element;
        if (const auto agg{data.as_opt<ip::aggregate_value>()}; agg && i < agg->elements.size()) {
            element = agg->elements[i];
        } else if (const auto text{data.as_opt<std::string>()}; text && i < text->size()) {
            element = intern_int(pool, big_int{u128{static_cast<u8>((*text)[i])}}, arr->underlying);
        }
        elements.emplace_back(
            element.value_or(pool.intern(ip::undefined_value{}, arr->underlying)));
    }
    return elements;
}

auto addresses::recast_address(ip::address_value address, types::type& target, const source& src)
    -> result<ip::address_value> {
    auto&      pool{a_.comp_.constants()};
    const auto want{types::pointee_of(target)};
    if (!want || want->get_kind() == types::type_kind::OPAQUE || address.pointee.empty()) {
        return address;
    }

    auto elements{address_elements(address, *want)};
    if (elements.empty()) { return address; }
    if (types::is_same_unqualified(*pool.value_at(elements.front()).type, *want)) {
        address.pointee = std::move(elements);
        return address;
    }

    // Values of another type with the same size and bits read as the new type, one each
    const auto size{heap_bytes{a_}.byte_size(*want)};
    if (!a_.bit_width(*want)) { return address; }
    const auto wider{[&]() -> result<ip::address_value> {
        if (const auto read{TRY(read_address(address, *want, src))}) { address.pointee = {*read}; }
        return address;
    }};
    for (auto& element : elements) {
        auto& held{*pool.value_at(element).type};
        if (heap_bytes{a_}.byte_size(held) != size || !a_.bit_width(held)) { return wider(); }
        if (known_is<ip::undefined_value>(pool, element)) {
            element = pool.intern(ip::undefined_value{}, *want);
            continue;
        }
        element = TRY(a_.value_of_bits(
            wrap_int(TRY(a_.bits_of(element, held, src)), *a_.bit_width(*want), false),
            *want,
            src));
    }
    address.pointee = std::move(elements);
    return address;
}

auto addresses::read_address(const ip::address_value& address, types::type& want, const source& src)
    -> result<stdx::option<ip::index>> {
    auto&      pool{a_.comp_.constants()};
    const auto elements{address_elements(address, want)};
    if (elements.empty()) { return stdx::none; }
    if (types::is_same_unqualified(*pool.value_at(elements.front()).type, want)) {
        return stdx::option<ip::index>{elements.front()};
    }

    // A wider type is read from the bits of the values it starts at, in the target's byte order
    const auto width{a_.bit_width(want)};
    if (!width) { return stdx::none; }
    const auto size{heap_bytes{a_}.byte_size(want)};
    const bool little{target::target_facts::resolve(a_.comp_.ctx().target_opts.triple_str).endian ==
                      "little"};
    big_int bits{};
    u64     covered{0};
    for (const auto element : elements) {
        if (covered >= size) { break; }
        auto&      held{*pool.value_at(element).type};
        const auto held_size{heap_bytes{a_}.byte_size(held)};
        if (!a_.bit_width(held) || known_is<ip::undefined_value>(pool, element) ||
            covered + held_size > size) {
            return stdx::none;
        }

        const auto held_bits{wrap_int(TRY(a_.bits_of(element, held, src)), held_size * 8, false)};
        bits = bits | held_bits.shl(8 * (little ? covered : size - covered - held_size));
        covered += held_size;
    }

    if (covered != size) { return stdx::none; }
    return stdx::option<ip::index>{TRY(a_.value_of_bits(wrap_int(bits, *width, false), want, src))};
}

auto addresses::step_address(ip::index ptr, const big_int& by, const source& src)
    -> result<stdx::option<ip::index>> {
    auto&      pool{a_.comp_.constants()};
    const auto address{pool.is_type(ptr) ? stdx::none : known_as<ip::address_value>(pool, ptr)};
    auto&      type{a_.type_of(operand{ptr})};
    const auto pointee{types::pointee_of(type)};
    if (!address || !pointee || address->len) { return stdx::none; }
    if (by.is_zero()) { return stdx::option<ip::index>{ptr}; }
    const auto size{heap_bytes{a_}.byte_size(*pointee)};

    // Without a global, only the values it points at are known, so it moves forward through them
    if (address->symbol.empty()) {
        const auto ahead{by.to_u128()};
        if (by.is_negative() || !ahead || *ahead > address->pointee.size()) { return stdx::none; }
        auto moved{*address};
        moved.pointee = address_elements(*address, *pointee);
        if (*ahead > moved.pointee.size()) { return stdx::none; }
        moved.pointee.erase(moved.pointee.begin(),
                            moved.pointee.begin() + static_cast<isize>(*ahead));
        return stdx::option<ip::index>{pool.intern(std::move(moved), type)};
    }

    // A frozen byte-addressed block moves by bytes, found again among its global's fields
    if (const auto alloc{a_.comp_.frozen_block_of(address->symbol)}) {
        const auto& fields{a_.comp_.alloc_at(comptime_place{*alloc}).heap->frozen_fields};
        const auto  first{static_cast<usize>(address->path.front())};

        if (address->path.empty() || first >= fields.size()) { return stdx::none; }
        const auto& field{fields[first]};
        if (address->path.size() != (field.cell ? 1U : 2U)) { return stdx::none; }
        const auto from{field.byte + (field.cell ? 0 : address->path.back())};
        const auto to{big_int{u128{from}} + (by * big_int{u128{size}})};
        const auto byte{to.to_u128()};
        if (to.is_negative() || !byte ||
            *byte > a_.comp_.alloc_at(comptime_place{*alloc}).heap->len) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_POINTER_OUT_OF_BOUNDS,
                                   "This moves a compile-time pointer outside its memory");
        }
        const ip::memory_value at{.alloc     = *alloc,
                                  .path      = {},
                                  .offset    = static_cast<u64>(*byte),
                                  .len       = 0,
                                  .serial    = a_.comp_.alloc_at(comptime_place{*alloc}).serial,
                                  .is_recast = false};
        return stdx::option<ip::index>{
            TRY(heap_bytes{a_}.frozen_byte_address(at, type, address->symbol, src))};
    }

    // A global's part is found by its path, and moves through the array holding it
    const auto global{a_.comp_.global_named(address->symbol)};
    if (!global) { return stdx::none; }
    std::vector<gsl::not_null<types::type*>> types{&global->type};
    for (const auto step : address->path) {
        auto& at{*types.back()};
        if (const auto st{at.get_data().as_opt<types::struct_t>()}) {
            types.emplace_back(&st->type_at(static_cast<usize>(step)));
        } else if (const auto arr{at.get_data().as_opt<types::array>()}) {
            types.emplace_back(&arr->underlying);
        } else {
            return stdx::none;
        }
    }

    // A pointer to a whole array of its pointee's size moves through the array's elements
    auto path{address->path};
    if (const auto arr{types.back()->get_data().as_opt<types::array>()};
        arr && heap_bytes{a_}.byte_size(arr->underlying) == size &&
        !types::is_same_unqualified(*types.back(), *pointee)) {
        path.emplace_back(0);
        types.emplace_back(&arr->underlying);
    }
    if (path.empty() || types.size() < 2) { return stdx::none; }
    const auto parent{types[types.size() - 2]->get_data().as_opt<types::array>()};
    if (!parent || heap_bytes{a_}.byte_size(parent->underlying) != size) { return stdx::none; }

    const auto to{big_int{u128{path.back()}} + by};
    const auto index{to.to_u128()};
    if (to.is_negative() || !index || *index > parent->len) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_POINTER_OUT_OF_BOUNDS,
            fmt::format("This moves a compile-time pointer outside its array, to "
                        "{} of {}",
                        to.to_string(),
                        parent->len));
    }
    path.back() = static_cast<u64>(*index);

    // A constant global's elements from there on are what it points at; a variable's are runtime's
    std::vector<ip::index>  elements;
    stdx::option<ip::index> known{global->const_init};
    if (!known && global->init_value && global->init_value->is_constant()) {
        known = global->init_value->constant_index();
    }
    if (global->is_constant && known) {
        stdx::option<ip::index> reached{*known};
        for (usize i{0}; i + 1 < path.size(); ++i) {
            const auto agg{reached ? known_as<ip::aggregate_value>(pool, *reached) : stdx::none};
            const auto path_at{static_cast<usize>(path[i])};
            reached = agg && path_at < agg->elements.size() ? agg->elements[path_at] : stdx::none;
        }
        if (reached) {
            const ip::address_value whole{.symbol = {}, .pointee = {*reached}};
            const auto              all{address_elements(whole, parent->underlying)};
            for (auto i{static_cast<usize>(path.back())}; i < all.size(); ++i) {
                elements.emplace_back(all[i]);
            }
        }
    }

    auto moved{*address};
    moved.path = std::move(path);
    moved.pointee =
        TRY(recast_address(
                ip::address_value{.symbol = {}, .pointee = std::move(elements)}, type, src))
            .pointee;
    return stdx::option<ip::index>{pool.intern(std::move(moved), type)};
}

auto addresses::global_element_address(ref           operand_ref,
                                       types::type&  address_type,
                                       const source& src) -> result<stdx::option<ip::index>> {
    auto&      pool{a_.comp_.constants()};
    const auto inst{as_inst(operand_ref)};
    const auto kind{inst ? stdx::option<tag>{a_.mod().tag_of(*inst)} : stdx::none};
    if (!kind || (*kind != tag::elem_val && *kind != tag::elem_ptr)) { return stdx::none; }
    ref object_ref{};
    ref index_ref{};
    if (*kind == tag::elem_val) {
        object_ref = a_.mod().data_of(*inst).bin.lhs;
        index_ref  = a_.mod().data_of(*inst).bin.rhs;
    } else {
        auto rec{a_.record(*inst)};
        object_ref = *rec.ref_field();
        index_ref  = *rec.ref_field();
    }
    const auto decl{a_.declared_global(object_ref)};
    if (!decl) { return stdx::none; }

    const auto array{a_.comptime_value(TRY(a_.resolve(object_ref, src)))};
    const auto at{a_.comptime_value(TRY(a_.resolve_value(index_ref, src)))};
    const auto index{at ? int_of(pool, *at).and_then([](const big_int& i) { return i.to_u128(); })
                        : stdx::none};
    if (!array || !index || pool.is_type(*array)) { return stdx::none; }
    auto&      array_type{*pool.value_at(*array).type};
    const auto arr{array_type.get_data().as_opt<types::array>()};
    if (!arr || *index >= arr->len) { return stdx::none; }

    const ip::address_value whole{.symbol = {}, .pointee = {*array}};
    auto                    elements{address_elements(whole, arr->underlying)};
    elements.erase(elements.begin(),
                   elements.begin() + static_cast<isize>(std::min<u128>(*index, elements.size())));
    return stdx::option<ip::index>{
        pool.intern(ip::address_value{.symbol  = TRY(a_.global_symbol(*decl, src)),
                                      .pointee = std::move(elements),
                                      .path    = {static_cast<u64>(*index)}},
                    address_type)};
}

} // namespace ghoti::sema::analysis
