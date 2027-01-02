#include "iteration.hh"

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "calls.hh"
#include "conformance.hh"
#include "drops.hh"
#include "dyn.hh"
#include "generators.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "heap_bytes.hh"
#include "index.hh"
#include "indexables.hh"
#include "match.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "tuples.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

using gir::instruction_kind;

// The most values a range used as a value, an array of them, may hold
constexpr usize MAX_RANGE_VALUES{usize{1} << 20};

[[nodiscard]] auto bounds_of(const module_t& m, inst_id range) -> range_bounds {
    return range_bounds_of(m, range);
}

// Whether `t` is a reference that leads to an array or a slice
[[nodiscard]] auto leads_to_items(const types::type& t) -> bool {
    if (t.get_kind() != types::type_kind::REFERENCE) { return false; }
    const auto to{types::pointee_of(t)->get_kind()};
    return to == types::type_kind::ARRAY || to == types::type_kind::SLICE;
}

// How many elements a known array, slice or string lists, none for a value that lists nothing
[[nodiscard]] auto listed_count(const ip::pool& pool, ip::index list) -> stdx::option<usize> {
    const auto& data{pool.value_at(list).data};
    if (const auto text{data.as_opt<std::string>()}) { return text->size(); }
    return data.as_opt<ip::aggregate_value>().transform(
        [](const ip::aggregate_value& held) { return held.elements.size(); });
}

// The element at `i` of a value `listed_count` counts
[[nodiscard]] auto listed_element(ip::pool& pool, ip::index list, types::type& elem, usize i)
    -> ip::index {
    const auto& data{pool.value_at(list).data};
    if (const auto text{data.as_opt<std::string>()}) {
        const auto byte{static_cast<u8>((*text)[i])};
        return intern_int(pool, big_int{static_cast<u128>(byte)}, elem);
    }
    const auto held{data.as<ip::aggregate_value>().elements[i]};
    return held.value_or(pool.intern(ip::undefined_value{}, elem));
}

} // namespace

auto range_bounds_of(const module_t& m, inst_id range) -> range_bounds {
    record_reader rec{m, m.data_of(range).pl.extra};
    const auto    lo{rec.ref_field()};
    const auto    hi{rec.ref_field()};
    return {.lo = lo, .hi = hi, .inclusive = (rec.u32_field() & flags::INCLUSIVE) != 0};
}

auto iteration::reject_type_iterable(ip::index known, const source& src) -> result<void> {
    const auto& pool{a_.comp_.constants()};
    if (!pool.is_type(known)) { return {}; }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TYPE_USED_AS_VALUE,
                           fmt::format("'{}' is a type, not a value to iterate",
                                       a_.comp_.ctx().type_display_name(pool.type_at(known))));
}

auto iteration::analyze_range(inst_id inst) -> result<operand> {
    // The `for` that iterates a range reads its bounds itself
    auto rec{a_.record(inst)};
    rec.skip_ref().skip_ref();
    if ((rec.u32_field() & flags::FOR_RANGE) != 0) { return a_.void_value(); }

    // Anywhere else a range is the array of the values it takes, typed by where it is used
    return anon_init{inst};
}

auto iteration::check_range_bounds(range_operands& r, const source& src) -> result<void> {
    // A cast that waits for its type takes the other bound's
    const auto settle{
        [&](stdx::option<operand>& bound, const stdx::option<operand>& other) -> result<void> {
            const auto cast{bound ? bound->as_opt<cast_ref>() : stdx::none};
            if (!cast || !other || other->is<cast_ref>()) { return {}; }
            auto& type{a_.type_of(*other)};
            if (is_int_like(type) && !types::is_comptime_numeric(type.get_kind())) {
                // An unrolled loop has to know its bounds, so one that may be known is worked out
                const auto known{[&]() -> result<operand> {
                    const auto scope{a_.comptime_scope()};
                    return a_.cast_target_inferred(*cast, type);
                }};
                if (r.unrolled) {
                    const auto before{a_.comp_.speculate()};
                    if (const auto made{known()}; made && a_.comptime_value(*made)) {
                        bound = *made;
                        return {};
                    }
                    a_.comp_.abandon(before);
                }
                bound = TRY(a_.cast_target_inferred(*cast, type));
            }
            return {};
        }};
    TRY(settle(r.lo, r.hi));
    TRY(settle(r.hi, r.lo));
    for (const auto& bound : {r.lo, r.hi}) {
        if (!bound) { continue; }
        if (const auto known{a_.comptime_value(*bound)};
            known && a_.comp_.constants().is_type(*known)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_USED_AS_VALUE,
                                   "A range bound must be a value, not a type");
        }
        // A bound waiting for its type says what it needs one for
        if (bound->is<cast_ref>()) { DISCARD(TRY(a_.concrete(*bound, src))); }
        const auto& type{a_.type_of(*bound)};
        if (type.is_poison()) { return stdx::err{stop::POISON}; }
        if (!is_int_like(type)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("A range's bounds must be integers; found '{}'",
                                               a_.comp_.ctx().type_display_name(type)));
        }
    }

    return {};
}

auto iteration::range_value(inst_id inst, stdx::option<types::type&> elem, const source& src)
    -> result<operand> {
    const auto bounds{bounds_of(a_.mod(), inst)};
    if (!bounds.lo || !bounds.hi) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_OPEN_RANGE,
                               "An open-ended range is only valid inside a subscript (`x[lo..]`, "
                               "`x[..hi]`, `x[..]`) or a `for` loop paired with an array or slice");
    }

    // Both bounds are known at compile time
    auto&      pool{a_.comp_.constants()};
    const auto bound{[&](ref r) -> result<operand> {
        const auto value{[&] {
            const auto scope{a_.comptime_scope()};
            return a_.resolve_value(r, src);
        }()};
        if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
        if (value && a_.comptime_value(*value) && pool.is_type(*a_.comptime_value(*value))) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_USED_AS_VALUE,
                                   "A range bound must be a value, not a type");
        }
        if (!value || !a_.comptime_value(*value) || !int_of(pool, *a_.comptime_value(*value))) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_OPEN_RANGE,
                "A range used as a value needs bounds known at compile time; only "
                "a `for` loop or a subscript takes runtime bounds");
        }

        return *value;
    }};
    const auto lo{TRY(bound(*bounds.lo))};
    const auto hi{TRY(bound(*bounds.hi))};
    const auto first{*int_of(pool, *a_.comptime_value(lo))};
    const auto last{*int_of(pool, *a_.comptime_value(hi))};

    // The element type is the one asked for, else a typed bound's, else an untyped one's default
    auto& element{[&] -> types::type& {
        if (elem) { return *elem; }
        for (const auto& b : {lo, hi}) {
            if (!types::is_comptime_numeric(a_.type_of(b).get_kind())) { return a_.type_of(b); }
        }

        const bool negative{first.is_negative() || last.is_negative()};
        return a_.builtin(negative ? types::type_kind::ISIZE : types::type_kind::USIZE);
    }()};

    // A range whose start is past its end counts down
    const bool    down{first > last};
    const big_int one{u128{1}};
    const auto    span{down ? first - last : last - first};
    const auto    count{bounds.inclusive ? span + one : span};
    if (count > big_int{u128{MAX_RANGE_VALUES}}) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::RANGE_VALUE_TOO_LARGE,
                               fmt::format("A range used as a value is an array of every value it "
                                           "takes, and this one has {}, more than {}; iterate it "
                                           "with `for` instead",
                                           count.to_string(),
                                           MAX_RANGE_VALUES));
    }

    // An integer element fits every value when it fits both ends, so only the ends are coerced
    const auto typed_at{[&](const big_int& at) -> result<ip::index> {
        const auto untyped{intern_int(pool, at, a_.builtin(types::type_kind::COMPTIME_INT))};
        const auto typed{
            TRY(a_.coerce_to(operand{untyped}, element, src, {.what = use_site::kind::STORE}))};
        return *a_.comptime_value(typed);
    }};
    const bool integer{types::is_integer(element.get_kind())};
    if (integer && !count.is_zero()) {
        DISCARD(TRY(typed_at(first)));
        DISCARD(TRY(typed_at(down ? first - (count - one) : first + (count - one))));
    }

    std::vector<stdx::option<ip::index>> values;
    values.reserve(static_cast<usize>(*count.to_u128()));
    for (auto at{first}; down ? (bounds.inclusive ? at >= last : at > last)
                              : (bounds.inclusive ? at <= last : at < last);
         at = down ? at - one : at + one) {
        values.emplace_back(integer ? intern_int(pool, at, element) : TRY(typed_at(at)));
    }

    auto& array{a_.comp_.ctx().get_array(types::mut::CONSTANT, false, values.size(), element)};
    return operand{pool.intern(ip::aggregate_value{std::move(values)}, array)};
}

auto iteration::analyze_bind(inst_id inst) -> result<operand> {
    // What a construct binds is set before its body runs
    if (const auto found{a_.values_.find(inst)}; found != a_.values_.end()) {
        if (a_.comp_.indexing(a_.u_)) { lsp_index{a_}.note_type(inst, found->second); }
        a_.name_variable(found->second, a_.record(inst).str_field(), a_.src_of(inst));
        if (a_.is_comptime()) { return drops{a_}.own_known(found->second); }
        return found->second;
    }
    // A construct that couldn't run has its body read with what it binds unknown
    ASSERT(a_.comp_.indexes_branches(), "a construct that runs sets what it binds");
    return stdx::err{stop::POISON};
}

auto iteration::usize_bound(ref r, const source& src) -> result<gir::value> {
    const auto value{TRY(a_.resolve_value(r, src))};
    const auto coerced{TRY(a_.coerce_to(
        value, a_.builtin(types::type_kind::USIZE), src, {.what = use_site::kind::STORE}))};
    return a_.as_runtime(coerced, src);
}

auto iteration::comptime_slice(ref               object_ref,
                               stdx::option<ref> lo_ref,
                               stdx::option<ref> hi_ref,
                               bool              inclusive,
                               const source&     src) -> result<operand> {
    auto& pool{a_.comp_.constants()};
    auto& ctx{a_.comp_.ctx()};

    const auto bound{[&](stdx::option<ref> r, usize fallback) -> result<usize> {
        if (!r) { return fallback; }
        const auto value{TRY(a_.resolve_value(*r, src))};
        const auto typed{TRY(a_.coerce_to(
            value, a_.builtin(types::type_kind::USIZE), src, {.what = use_site::kind::STORE}))};
        const auto number{int_of(pool, TRY(a_.require_comptime(typed, src)))};
        const auto small{number ? number->to_u128() : stdx::none};
        return small ? static_cast<usize>(*small) : usize{0};
    }};
    const auto range{[&](usize length) -> result<std::pair<usize, usize>> {
        const auto lo{TRY(bound(lo_ref, 0))};
        auto       hi{TRY(bound(hi_ref, length))};
        // The end itself is an item, so it is checked before the step past it could wrap
        const bool past{hi_ref && inclusive && hi >= length};
        if (hi_ref && inclusive && !past) { ++hi; }
        if (past || lo > hi || hi > length) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("slice range {}..{} is out of bounds for length {}", lo, hi, length));
        }

        return std::pair{lo, hi};
    }};

    // A runtime body's storage, folded again here, stays at runtime
    const auto object_inst{as_inst(object_ref)};
    const auto analyzed{object_inst ? a_.values_.find(*object_inst) : a_.values_.end()};
    if (a_.gir_fn_ && analyzed != a_.values_.end() &&
        (analyzed->second.is<place>() || analyzed->second.is<global_ref>() ||
         analyzed->second.is<slot_value>())) {
        return a_.comp_.needs_runtime(a_.u_, src);
    }

    // A slice of comptime memory views it, so writes through the slice reach the memory
    const auto viewed{TRY(a_.resolve(object_ref, src))};
    const auto held{a_.held_address(viewed)};
    const bool raw{a_.type_of(held).get_kind() == types::type_kind::POINTER};
    if (const auto view{raw ? stdx::none : TRY(a_.view_of(viewed, src))}) {
        const auto [lo, hi]{TRY(range(static_cast<usize>(view->len)))};
        const auto made{a_.memory_slice(*view, lo, hi)};
        if (view->is_mutable || !TRY(through_poly(object_ref, src))) { return operand{made}; }
        // One reached through a `mut?` parameter is as writable as that is
        auto data{pool.value_at(made).data};
        return operand{
            pool.intern(std::move(data), ctx.get_slice(types::mut::POLY, false, *view->elem))};
    }

    // A slice of a global array or nested array is its first element address and length
    if (const auto global{viewed.as_opt<global_ref>()}; global && !a_.gir_fn_) {
        auto&      global_type{*global->type};
        const auto arr{global_type.get_data().as_opt<types::array>()};
        if (!arr) { return a_.comp_.needs_runtime(a_.u_, src); }
        const auto [lo, hi]{TRY(range(TRY(analyzer::known_length(arr->len))))};
        // A `let mut` global's array is as writable as the global
        const auto mut{types::mut::MUTABLE};
        auto       path{global->path};
        path.emplace_back(lo);
        return operand{pool.intern(ip::address_value{.symbol  = std::string{global->symbol},
                                                     .pointee = {},
                                                     .path    = std::move(path),
                                                     .len     = u64{hi - lo}},
                                   ctx.get_slice(mut, false, arr->underlying))};
    }

    // An element pointer slices the elements from where it points
    if (const auto pointee{types::pointee_of(a_.type_of(held))}; raw && pointee) {
        if (const auto view{TRY(a_.pointed_view(held, src))}) {
            const auto [lo, hi]{TRY(range(static_cast<usize>(view->len)))};
            return operand{a_.memory_slice(*view, lo, hi)};
        }
        // A pointer into a constant holds the items from there on
        const auto known{a_.comptime_value(held)};
        const auto address{known ? known_as<ip::address_value>(pool, *known) : stdx::none};
        if (address && address->pointee.size() > 1) {
            std::vector<stdx::option<ip::index>> items{address->pointee.begin(),
                                                       address->pointee.end()};
            const auto [lo, hi]{TRY(range(items.size()))};
            auto& slice_type{
                ctx.get_slice(types::mut::CONSTANT, false, *ctx.pool.value_type(*pointee))};
            return operand{pool.intern(ip::aggregate_value{std::vector<stdx::option<ip::index>>{
                                           items.begin() + static_cast<idiff>(lo),
                                           items.begin() + static_cast<idiff>(hi)}},
                                       slice_type)};
        }
        // One array or slice alone is an item, not the items around the pointer
        if (pointee->get_data().is<types::array>() || pointee->get_data().is<types::slice>()) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   "This pointer reaches one item, not items a slice could view; "
                                   "slice what it points to, as `(*p)[a..b]`");
        }
    }

    const auto object{TRY(a_.resolve_value(object_ref, src))};
    auto       known{TRY(a_.comptime_referent(object, src))};
    if (!known) { known = a_.comptime_value(object); }
    if (!known) { return a_.comp_.needs_runtime(a_.u_, src); }

    TRY(reject_type_iterable(*known, src));
    // Reading the object's parts before interning, which may move what the pool holds
    auto&       type{pool.value_at(*known).type.value_or(a_.builtin(types::type_kind::VOID_))};
    const auto& data{pool.value_at(*known).data};
    stdx::option<std::string>            text;
    std::vector<stdx::option<ip::index>> elements;
    if (const auto s{data.as_opt<std::string>()}) {
        text = *s;
    } else if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        elements = agg->elements;
    } else if (data.is<ip::undefined_value>()) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "slicing an undefined value at compile time");
    } else if (type.get_data().is<types::array>() || type.get_data().is<types::slice>() ||
               types::pointee_of(type)) {
        // An address of storage only the running program has
        return a_.comp_.needs_runtime(a_.u_, src);
    } else {
        return unsliceable(type, src);
    }

    const auto elem{[&] -> stdx::option<types::type&> {
        if (const auto arr{type.get_data().as_opt<types::array>()}) { return arr->underlying; }
        if (const auto s{type.get_data().as_opt<types::slice>()}) { return s->underlying; }
        return stdx::none;
    }()};
    if (!elem) { return unsliceable(type, src); }

    // A copy of mutable elements would miss writes through the slice
    if (!type.is_constant()) { return a_.comp_.needs_runtime(a_.u_, src); }

    const auto length{text ? text->size() : elements.size()};
    const auto [lo, hi]{TRY(range(length))};

    // What a `mut?` parameter lends is as writable as the parameter, known or not
    const bool poly{TRY(through_poly(object_ref, src))};
    auto& slice_type{ctx.get_slice(poly ? types::mut::POLY : types::mut::CONSTANT, false, *elem)};
    if (text) { return operand{pool.intern(text->substr(lo, hi - lo), slice_type)}; }
    return operand{pool.intern(
        ip::aggregate_value{std::vector<stdx::option<ip::index>>{
            elements.begin() + static_cast<idiff>(lo), elements.begin() + static_cast<idiff>(hi)}},
        slice_type)};
}

auto iteration::through_poly(ref r, const source& src) -> result<bool> {
    const auto& m{a_.mod()};
    for (auto at{as_inst(r)}; at;) {
        switch (m.tag_of(*at)) {
        case tag::load:
        case tag::deref:     at = as_inst(m.data_of(*at).un.operand); break;
        case tag::elem_val:  at = as_inst(m.data_of(*at).bin.lhs); break;
        case tag::field_val:
        case tag::field_ptr:
        case tag::elem_ptr:
        case tag::slice:     at = as_inst(*a_.record(*at).ref_field()); break;
        case tag::let_value: {
            auto rec{a_.record(*at)};
            rec.skip_str().skip_ref();
            at = as_inst(*rec.ref_field());
            break;
        }
        case tag::ref_of: {
            auto       rec{a_.record(*at)};
            const auto of{*rec.ref_field()};
            if ((rec.u32_field() & flags::POLY) == 0) { return false; }
            at = as_inst(of);
            break;
        }
        // What a `mut?` method gives stays as its receiver is while its caller's body runs
        case tag::call:
        case tag::field_call: {
            const auto given{a_.type_held(inst_ref(*at))};
            return given && given->is_poly();
        }
        case tag::param: {
            auto rec{a_.record(*at)};
            rec.skip_str();
            const auto type_body{rec.body_field()};
            rec.skip_body();
            const bool self{(rec.u32_field() & flags::PARAM_SELF) != 0};
            if (self) {
                const auto how{static_cast<ast::type_modifier::modifier>(rec.u32_field())};
                return ast::type_modifier{how}.is_poly();
            }
            return !type_body.empty() && TRY(a_.eval_type(type_body, src))->is_poly();
        }
        default: return false;
        }
    }
    return false;
}

auto iteration::indexed_pack_name(const source& src) const -> std::string_view {
    // The pack's name, which the diagnostics spell, is the indexed expression's
    const auto node{src.as_opt<ast::node_id>()};
    const auto index{node ? a_.u_.source->ast.get_as_opt<ast::index_expr>(*node) : stdx::none};
    const auto ident{index ? a_.u_.source->ast.get_as_opt<ast::identifier_expr>(index->array)
                           : stdx::none};
    return ident ? std::string_view{ident->name} : std::string_view{"pack"};
}

auto iteration::pack_slice(pack_ref          pack,
                           stdx::option<ref> lo_ref,
                           stdx::option<ref> hi_ref,
                           bool              inclusive,
                           const source&     src) -> result<operand> {
    const auto name{indexed_pack_name(src)};
    const auto len{static_cast<i128>(a_.packs_[pack.index].size())};
    const auto bound{[&](stdx::option<ref> at, i128 fallback) -> result<i128> {
        if (!at) { return fallback; }
        const auto value{[&] -> result<operand> {
            const auto scope{a_.comptime_scope()};
            return a_.resolve_value(*at, src);
        }()};
        if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
        const auto known{value ? a_.comptime_value(*value) : stdx::none};
        const auto exact{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
        const auto small{exact ? exact->to_i128() : stdx::none};
        if (!small) {
            return a_.comp_.report(
                a_.u_,
                as_inst(*at).transform([&](inst_id i) { return a_.src_of(i); }).value_or(src),
                sema::error::PACK_INDEX_NOT_CONST,
                fmt::format("'{}[lo..hi]' requires compile-time constant bounds", name));
        }

        return *small;
    }};

    const auto lo{TRY(bound(lo_ref, 0))};
    const auto hi{TRY(bound(hi_ref, len)) + (inclusive && hi_ref ? 1 : 0)};
    if (lo < 0 || hi > len || lo > hi) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::PACK_INDEX_OUT_OF_RANGE,
                               fmt::format("pack slice {}..{} out of range for '{}' (len {})",
                                           static_cast<i64>(lo),
                                           static_cast<i64>(hi),
                                           name,
                                           static_cast<i64>(len)));
    }

    const auto&          elements{a_.packs_[pack.index]};
    std::vector<operand> picked{elements.begin() + static_cast<idiff>(lo),
                                elements.begin() + static_cast<idiff>(hi)};
    a_.packs_.emplace_back(std::move(picked));
    return operand{pack_ref{.index = static_cast<u32>(a_.packs_.size() - 1)}};
}

auto iteration::unsliceable(types::type& type, const source& src) -> result<operand> {
    const auto name{a_.comp_.ctx().type_display_name(type)};
    if (type.get_kind() == types::type_kind::VECTOR) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("A vector can't be sliced; convert '{}' to an array first", name));
    }

    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TYPE_MISMATCH,
                           fmt::format("Can only index slices, arrays, and pointers; found '{}'{}",
                                       name,
                                       indexables{a_}.hint_for(type)));
}

auto iteration::analyze_slice(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  object_ref{*rec.ref_field()};
    const auto  lo_ref{rec.ref_field()};
    const auto  hi_ref{rec.ref_field()};
    const bool  inclusive{(rec.u32_field() & flags::INCLUSIVE) != 0};

    // A pack's slice is the pack of the elements its compile-time bounds select
    const auto object{TRY(tuples{a_}.resolve_object(object_ref, src))};
    if (const auto pack{object.as_opt<pack_ref>()}) {
        return pack_slice(*pack, lo_ref, hi_ref, inclusive, src);
    }
    if (const auto tuple{tuples{a_}.indexed_tuple(object)}) {
        return tuples{a_}.tuple_slice(*tuple, object_ref, {lo_ref, hi_ref, inclusive}, src);
    }
    if (const auto at{object.as_opt<place>()};
        at && at->packed && at->pointee->get_kind() == types::type_kind::ARRAY) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_PACKED_FIELD_ADDRESS,
                               "cannot slice a field of a 'packed struct', whose items are bits of "
                               "it; copy it into a local first");
    }
    if (const auto view{TRY(indexables{a_}.view_of(object_ref, inst, object, src))}) {
        return indexables{a_}.as_view(object_ref, *view, [&] { return analyze_slice(inst); });
    }

    // Only a loop or a range value counts down, a subscript never does
    if (lo_ref && hi_ref) {
        const auto known_bound{[&](ref r) -> result<stdx::option<big_int>> {
            const auto value{a_.comptime_value(TRY(a_.resolve_value(r, src)))};
            if (!value || a_.comp_.constants().is_type(*value)) { return stdx::option<big_int>{}; }
            return int_of(a_.comp_.constants(), *value);
        }};
        const auto lo{TRY(known_bound(*lo_ref))};
        const auto hi{TRY(known_bound(*hi_ref))};
        if (lo && hi && *lo > (inclusive ? *hi + big_int{i128{1}} : *hi)) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_OPEN_RANGE,
                fmt::format("A subscript range cannot count down ({} to {}); only "
                            "`for` loops and range values may",
                            lo->to_string(),
                            hi->to_string()));
        }
    }

    if (a_.is_comptime()) { return comptime_slice(object_ref, lo_ref, hi_ref, inclusive, src); }

    auto&      ctx{a_.comp_.ctx()};
    auto&      usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto lo{lo_ref ? TRY(usize_bound(*lo_ref, src)) : a_.usize_constant(0)};

    auto base{TRY(a_.address_of(object_ref, src))};
    if (const auto r{base.pointee->get_data().as_opt<types::reference>()}) {
        const bool writes{!base.pointee->is_constant() && !base.pointee->is_poly()};
        base = place{.address    = gir::value{a_.load(base).data, r->underlying},
                     .pointee    = &r->underlying,
                     .is_mutable = writes,
                     .poly       = base.pointee->is_poly()};
    }

    auto&      source_type{*base.pointee};
    const auto elem{[&] -> stdx::option<types::type&> {
        if (const auto arr{source_type.get_data().as_opt<types::array>()}) {
            return arr->underlying;
        }

        if (const auto s{source_type.get_data().as_opt<types::slice>()}) { return s->underlying; }

        if (const auto p{source_type.get_data().as_opt<types::pointer>()}) { return p->underlying; }

        return stdx::none;
    }()};
    if (!elem) { return unsliceable(source_type, src); }
    const bool from_pointer{source_type.get_kind() == types::type_kind::POINTER};
    if (from_pointer && (!hi_ref || !lo_ref)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_OPEN_RANGE,
                               "An open-ended range needs a known length; index a pointer with an "
                               "explicit `lo..hi` range instead");
    }
    // An array's slice is as writable as the path to it, a pointer's as the pointer says
    const bool of_array{source_type.get_kind() == types::type_kind::ARRAY};
    const bool writable{of_array ? base.is_mutable : !source_type.is_constant()};
    const bool poly{of_array ? base.poly : source_type.is_poly()};
    const auto mut{writable ? types::mut::MUTABLE : types::mut::CONSTANT};
    auto&      result_type{ctx.get_slice(poly ? types::mut::POLY : mut, false, *elem)};
    auto&      ptr_type{ctx.get_slot_pointer(mut, *elem)};

    gir::value base_ptr;
    gir::value length;
    if (from_pointer) {
        // A pointer has no length, so only its bounds' order is checked
        base_ptr = a_.load(base);
        TRY(a_.check_not_null(base_ptr, src));
    } else if (const auto arr{source_type.get_data().as_opt<types::array>()}) {
        base_ptr = gir::value{
            a_.builder_.emit_get_element_ptr(base.address, {a_.usize_constant(0)}, ptr_type),
            ptr_type};
        length = a_.length_constant(arr->len);
    } else {
        const auto ptr_slot{a_.builder_.emit_get_element_ptr(
            base.address, {a_.usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
        base_ptr =
            gir::value{a_.builder_.emit_load(gir::value{ptr_slot, ptr_type}, ptr_type), ptr_type};
        const auto len_slot{a_.builder_.emit_get_element_ptr(
            base.address, {a_.usize_constant(SLICE_LEN_FIELD)}, usize_type)};
        length = gir::value{a_.builder_.emit_load(gir::value{len_slot, usize_type}, usize_type),
                            usize_type};
    }

    // A constant end past a known length fails on every run, so it is reported now
    const auto known_length{[&] -> stdx::option<u64> {
        if (const auto arr{source_type.get_data().as_opt<types::array>()}) {
            return arr->len.known().transform([](usize len) { return u64{len}; });
        }
        const auto sliced{as_inst(object_ref)};
        const auto found{sliced ? a_.known_slice_lengths_.find(*sliced)
                                : a_.known_slice_lengths_.end()};
        if (found == a_.known_slice_lengths_.end()) { return stdx::none; }
        return found->second;
    }()};
    if (known_length && hi_ref) {
        const auto known{a_.speculated_value(*hi_ref, src)};
        const auto end{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
        const auto small{end ? end->to_u128() : stdx::none};
        if (small && *small + (inclusive ? 1U : 0U) > *known_length) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::SLICE_OUT_OF_BOUNDS,
                                   fmt::format("Slice end {} is out of bounds for a length of {}",
                                               static_cast<u64>(*small + (inclusive ? 1U : 0U)),
                                               *known_length));
        }
    }

    auto hi{hi_ref ? TRY(usize_bound(*hi_ref, src)) : length};

    // Constant bounds give the slice a constant length, which a range copy checks statically
    const auto constant_of{[&](const gir::value& v) -> stdx::option<u64> {
        if (!v.is_constant()) { return stdx::none; }
        const auto n{int_of(a_.comp_.constants(), v.constant_index())};
        const auto small{n ? n->to_u128() : stdx::none};
        if (!small) { return stdx::none; }
        return static_cast<u64>(*small);
    }};
    const auto known_lo{constant_of(lo)};
    // An inclusive end at the largest `usize` has no end past it, so it stays unknown
    const auto known_hi{constant_of(hi).and_then([&](u64 h) -> stdx::option<u64> {
        if (inclusive && h == ~u64{0}) { return stdx::none; }
        return h + (inclusive ? 1U : 0U);
    })};
    if (hi_ref && inclusive) {
        // The end is checked before one is added, which would wrap at the largest `usize`
        if (a_.runtime_safety() && !known_hi) {
            const auto limit{from_pointer
                                 ? a_.usize_constant(a_.comp_.ptr_bits() >= 64
                                                         ? ~u64{0}
                                                         : (u64{1} << a_.comp_.ptr_bits()) - 1)
                                 : length};
            const auto below{a_.builder_.emit_binary(instruction_kind::LT, hi, limit, bool_type)};
            TRY(a_.guard(gir::value{below, bool_type}, gir::checks::SLICE_OUT_OF_BOUNDS, src));
        }
        hi = gir::value{
            a_.builder_.emit_binary(instruction_kind::ADD, hi, a_.usize_constant(1), usize_type),
            usize_type};
    }

    if (a_.runtime_safety() && from_pointer) {
        const auto lo_le_hi{a_.builder_.emit_binary(instruction_kind::LE, lo, hi, bool_type)};
        TRY(a_.guard(gir::value{lo_le_hi, bool_type}, gir::checks::SLICE_OUT_OF_BOUNDS, src));
    } else if (a_.runtime_safety()) {
        const auto lo_le_hi{a_.builder_.emit_binary(instruction_kind::LE, lo, hi, bool_type)};
        const auto hi_le_len{a_.builder_.emit_binary(instruction_kind::LE, hi, length, bool_type)};
        const auto in_bounds{a_.builder_.emit_binary(instruction_kind::AND,
                                                     gir::value{lo_le_hi, bool_type},
                                                     gir::value{hi_le_len, bool_type},
                                                     bool_type)};
        TRY(a_.guard(gir::value{in_bounds, bool_type}, gir::checks::SLICE_OUT_OF_BOUNDS, src));
    }

    const auto new_ptr{a_.builder_.emit_get_element_ptr(base_ptr, {lo}, ptr_type)};
    const bool known{known_lo && known_hi && *known_lo <= *known_hi};
    if (known) { a_.known_slice_lengths_.insert_or_assign(inst, *known_hi - *known_lo); }
    const auto new_len{
        known ? a_.usize_constant(*known_hi - *known_lo)
              : gir::value{a_.builder_.emit_binary(instruction_kind::SUB, hi, lo, usize_type),
                           usize_type}};
    return a_.assemble_slice(gir::value{new_ptr, ptr_type}, new_len, result_type);
}

auto iteration::known_range(const range_operands& r, bool inclusive) -> stdx::option<value_range> {
    const auto known{[&](const stdx::option<operand>& bound) -> stdx::option<big_int> {
        const auto index{bound ? a_.comptime_value(*bound) : stdx::none};
        return index ? int_of(a_.comp_.constants(), *index) : stdx::none;
    }};
    const auto start{r.lo ? known(r.lo) : stdx::option<big_int>{big_int{i128{0}}}};
    const auto end{known(r.hi)};
    if (!start || !end) { return stdx::none; }
    // The last value is the end itself only for `..=`
    const auto one{big_int{i128{1}}};
    if (*start > *end) { return value_range{.lo = inclusive ? *end : *end + one, .hi = *start}; }
    if (*start == *end) { return value_range{.lo = *start, .hi = *start}; }
    return value_range{.lo = *start, .hi = inclusive ? *end : *end - one};
}

auto iteration::counter_type(const range_operands& r) -> types::type& {
    auto& usize_type{a_.builtin(types::type_kind::USIZE)};

    // A bare literal bound counts in the other bound's type
    types::type* elem{r.lo ? &a_.type_of(*r.lo) : &usize_type};
    if (r.lo && r.hi && r.lo_is_literal && types::is_integer(a_.type_of(*r.hi).get_kind())) {
        elem = &a_.type_of(*r.hi);
    }

    // Untyped bounds count in `usize`, or in `isize` once one is negative
    if (elem->get_kind() == types::type_kind::COMPTIME_INT &&
        (!r.hi || a_.type_of(*r.hi).get_kind() == types::type_kind::COMPTIME_INT)) {
        const auto negative{[&](const stdx::option<operand>& bound) {
            const auto index{bound ? a_.comptime_value(*bound) : stdx::none};
            const auto value{index ? int_of(a_.comp_.constants(), *index) : stdx::none};
            return value && value->is_negative();
        }};
        elem = &a_.builtin(negative(r.lo) || negative(r.hi) ? types::type_kind::ISIZE
                                                            : types::type_kind::USIZE);
    }

    return a_.comp_.ctx().default_concrete(*elem);
}

auto iteration::iterator_in(types::type& given, const source& src)
    -> result<stdx::option<types::type&>> {
    auto& type{given.get_kind() == types::type_kind::REFERENCE ? *types::pointee_of(given) : given};
    if (type.is_poison() || type.get_kind() == types::type_kind::ARRAY ||
        type.get_kind() == types::type_kind::SLICE) {
        return stdx::option<types::type&>{};
    }
    auto&      iterator{*TRY(a_.comp_.prelude_type("Iterator", a_.u_, src))};
    const bool iterates{dyn_meets(type, iterator) ||
                        TRY(comp::conformance{a_.comp_}.implements(type, iterator))};
    return iterates ? stdx::option<types::type&>{type} : stdx::none;
}

auto iteration::walked_at(inst_id inst, usize at, types::type& given)
    -> result<stdx::option<walked_iterator>> {
    auto rec{a_.record(inst)};
    rec.skip_str().skip_u32();
    const auto iterables{rec.refs_field()};
    rec.skip_body().skip_body();
    const auto cursors{rec.body_field()};
    usize      slot{0};
    for (usize i{0}; i < at; ++i) {
        const auto before{as_inst(iterables[i])};
        if (!before || a_.mod().tag_of(*before) != tag::range) { ++slot; }
    }

    const inst_id cursor{cursors[2 * slot]};
    const auto&   src{a_.src_of(cursor)};
    const auto    type{TRY(iterator_in(given, src))};
    if (!type) { return stdx::option<walked_iterator>{}; }
    walked_iterator out{.type   = type.get(),
                        .cursor = inst_ref(cursor),
                        .item   = inst_ref(cursors[(2 * slot) + 1]),
                        .src    = src};

    if (given.get_kind() == types::type_kind::REFERENCE) {
        if (!given.is_constant()) { return stdx::option<walked_iterator>{out}; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ASSIGNMENT_TO_CONST,
                               fmt::format("A `for` advances the iterator it walks, and this is a "
                                           "read-only reference to a '{}'",
                                           a_.comp_.ctx().type_display_name(*type)));
    }

    // A copy would leave the iterator the program can still name where it was
    const auto node{src.as_opt<ast::node_id>()};
    if (!node ||
        !node->any<ast::identifier_expr, ast::dot_expr, ast::index_expr, ast::dereference_expr>()) {
        return stdx::option<walked_iterator>{out};
    }
    const auto                  start{a_.u_.source->ast.location_of(*node)};
    const auto                  written{a_.u_.source->source_of(*node)};
    std::vector<diagnostic_fix> fixes;
    for (const std::string_view how : {"&mut ", "move "}) {
        fixes.emplace_back<diagnostic_fix>({
            .title = fmt::format("Write `{}{}`", how, written),
            .edits = {fix_edit{.span = source_span{start, start}, .replacement = std::string{how}}},
        });
    }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::COPIED_ITERATOR,
        fmt::format("A `for` advances the iterator it walks; write `&mut {0}` to "
                    "go on using '{0}' afterwards, or `move {0}` to hand it over",
                    written),
        stdx::none,
        std::move(fixes));
}

auto iteration::advance(walked_iterator& walked) -> result<void> {
    auto&      iterator{*TRY(a_.comp_.prelude_type("Iterator", a_.u_, walked.src))};
    const auto cursor{*as_inst(walked.cursor)};
    // What an item borrows is worked out from the `next` that gives it
    auto       item{TRY([&] -> result<operand> {
        const auto outer{std::exchange(a_.calling_, as_inst(walked.item))};
        const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
        if (walked.type->get_data().is<types::dyn_t>()) {
            const auto given{TRY(
                dyn_objects{a_}.call_dyn(cursor, a_.values_.at(cursor), "next", {}, walked.src))};
            if (given) { return *given; }
        }
        return a_.call_method(*walked.type, walked.cursor, "next", {}, {}, walked.src, iterator);
    }())};
    const auto made{*as_inst(walked.item)};
    const bool owned{!types::pointee_of(a_.type_of(item)) &&
                     TRY(drops{a_}.needed(a_.type_of(item)))};
    if (owned && a_.is_comptime()) {
        item = TRY(drops{a_}.own_known(item));
    } else if (owned && item.is<gir::value>()) {
        auto&      type{a_.type_of(item)};
        const auto slot{a_.spill(item.as<gir::value>(), type, false)};
        item = slot_value{.address = slot.address, .type = &type};
    }
    if (owned) { a_.temps_.insert(made); }
    walked.owned = owned;
    a_.values_.insert_or_assign(made, item);
    walked.shape.emplace(
        TRY(unwrap{a_}.capture_shape(item, stdx::none, "for", walked.src, walked.src)));
    walked.flow.emplace(TRY(unwrap{a_}.emit_flow(walked.item, item, *walked.shape, walked.src)));
    return {};
}

auto iteration::open_items(inst_id                      inst,
                           const ast::for_loop_expr&    loop,
                           gsl::span<const walked_item> items) -> void {
    analyzer::subject_scope scope{.construct = inst, .subjects = {}};
    for (const auto& [at, walked] : items) {
        if (!walked->owned) { continue; }
        // A name that holds the item has it, and anything else leaves it to the pass
        const auto& capture{loop.captures[at]};
        const auto  name{match{a_}.capture_name(capture)};
        const bool  taken{capture.modifier.is_value() && !name.empty() && name != "_"};
        const auto& item{*walked->shape->output};
        const bool  left{!taken && types::must_release(a_.comp_.ctx().must_release_types, item)};
        scope.subjects.emplace_back<analyzer::tested_subject>(
            {.value  = *as_inst(walked->item),
             .taken  = taken ? std::vector<analyzer::part_path>{{"some"}}
                             : std::vector<analyzer::part_path>{},
             .let_go = left ? stdx::option<const types::type&>{item} : stdx::none});
    }
    a_.subject_scopes_.emplace_back(std::move(scope));
}

auto iteration::keeps(inst_id bind) const -> bool {
    const auto name{a_.record(bind).str_field()};
    return !name.empty() && name != "_";
}

auto iteration::drop_items(gsl::span<const walked_item> items, const source& src) -> result<void> {
    for (const auto& [_, walked] : items) {
        if (!walked->owned) { continue; }
        TRY(drops{a_}.drop_item(*as_inst(walked->item), src));
    }
    return {};
}

auto iteration::bind_item(inst_id inst, usize at, inst_id bind, const walked_iterator& walked)
    -> result<void> {
    const auto& loop{
        a_.u_.source->ast.get_as<ast::for_loop_expr>(*a_.src_of(inst).as_opt<ast::node_id>())};
    a_.values_.insert_or_assign(
        bind, TRY(unwrap{a_}.payload_capture(loop.captures[at], *walked.flow, *walked.shape)));
    return {};
}

auto iteration::item_at(inst_id loop, usize at) const -> inst_id {
    auto rec{a_.record(loop)};
    rec.skip_str().skip_u32();
    const auto iterables{rec.refs_field()};
    rec.skip_body().skip_body();
    const auto cursors{rec.body_field()};
    usize      slot{0};
    for (usize i{0}; i < at; ++i) {
        const auto before{as_inst(iterables[i])};
        if (!before || a_.mod().tag_of(*before) != tag::range) { ++slot; }
    }
    return cursors[(2 * slot) + 1];
}

auto iteration::container_of(ref iterable, inst_id item, const source& src)
    -> result<walked_container> {
    const auto stored{TRY(calls{a_}.read_place(iterable, src, true))};
    auto       container{stored ? *stored : TRY(a_.address_of(iterable, src))};
    auto&      written{a_.binding_view(iterable, *container.pointee)};
    container.address = gir::value{container.address.data, written};
    // One that can be indexed is walked as the slice its `view` gives, unless it is an iterator
    if (!TRY(iterator_in(written, src))) {
        if (const auto view{TRY(indexables{a_}.view_of(iterable, item, operand{container}, src))}) {
            return walked_container{.items    = TRY(indexables{a_}.place_of(*view, src)),
                                    .borrowed = true};
        }
    }

    // A reference to an array or a slice is walked as what it refers to
    const bool borrowed{leads_to_items(written)};
    if (borrowed) {
        const gir::value to{a_.builder_.emit_load(container.address, written), written};
        container      = TRY(a_.pointer_place(operand{to}, src));
        container.poly = written.is_poly();
    }
    return walked_container{.items = container, .borrowed = borrowed};
}

auto iteration::items_behind(ref iterable, inst_id item, const operand& held, const source& src)
    -> result<operand> {
    // Its items have to be known, so its `view` runs at compile time in an `unroll` as well
    const auto view{[&] {
        const auto scope{a_.comptime_scope()};
        return indexables{a_}.view_of(iterable, item, held, src);
    }()};
    if (view && *view) { return **view; }
    const bool unknown{!view && view.error() == stop::RUNTIME && !a_.is_comptime()};
    if (!view && !unknown) { return stdx::err{view.error()}; }
    if (unknown || held.is<pack_ref>()) { return held; }
    // An array in compile-time memory is walked through the reference, which may write it
    if (!leads_to_items(a_.type_of(held)) || TRY(a_.view_of(held, src))) { return held; }
    // A reference that a `let mut` holds is read first
    const auto referent{TRY(a_.comptime_referent(a_.held_address(held), src))};
    return referent ? operand{*referent} : held;
}

auto iteration::not_iterable(types::type& type, usize at, const source& src) -> stop {
    const auto& ctx{a_.comp_.ctx()};
    auto& held{type.get_kind() == types::type_kind::REFERENCE ? *types::pointee_of(type) : type};
    std::string why;

    // A stream's items are awaited, which the loop says after its captures
    std::vector<diagnostic_fix> fixes;
    const auto                  stream{generators{a_}.is_stream(held, src)};
    if (!stream) { return stream.error(); }
    if (*stream) {
        why   = "; a stream's items are awaited, with `.await` after the captures";
        fixes = generators{a_}.for_await_fixes(src);
    } else if (const auto has_iter{a_.has_direct_member(held, "iter")}; has_iter && *has_iter) {
        why = "; its `.iter()` gives an iterator over what it holds";
        const auto loop{src.as_opt<ast::node_id>()};
        const auto node{loop ? a_.u_.source->ast.get_as_opt<ast::for_loop_expr>(*loop)
                             : stdx::none};
        if (node && &held == &type) {
            const auto end{a_.u_.source->ast.end_location_of(ast::node_id{node->iterables[at]})};
            fixes.emplace_back<diagnostic_fix>({
                .title = "Add `.iter()`",
                .edits = {fix_edit{.span = source_span{end, end}, .replacement = ".iter()"}},
            });
        }
    }
    return a_.comp_
        .report(a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("A `for` iterates over ranges, arrays, slices and iterators, not a "
                            "'{}'{}",
                            ctx.type_display_name(type),
                            why),
                stdx::none,
                std::move(fixes))
        .error();
}

auto iteration::run_for(inst_id                  inst,
                        gsl::span<const ref>     iterables,
                        const for_captures&      captures,
                        gsl::span<const inst_id> body,
                        gsl::span<const inst_id> else_body) -> result<operand> {
    const auto& binds{captures.binds};
    const auto& src{a_.src_of(inst)};
    auto&       pool{a_.comp_.constants()};
    auto        loop_rec{a_.record(inst)};
    loop_rec.skip_str();
    const bool unrolled{(loop_rec.u32_field() & flags::UNROLL) != 0};

    // Each iterable's values: a range counts from its start, a container lists its elements
    struct source_values {
        stdx::option<big_int>       start;
        bool                        descending{false};
        gsl::not_null<types::type*> elem;
        // Gives the element at an index, read when its turn comes
        std::function<result<operand>(usize)> read{};
        // Its values come one `next` at a time instead
        stdx::option<walked_iterator> walked{};
        // The values a closed range's counter takes
        stdx::option<value_range> range{};
    };
    std::vector<source_values> sources;
    bool                       walks{false};
    stdx::option<usize>        length;
    const auto                 not_static{[&](std::string_view why) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNROLLED_LOOP_COUNT_NOT_STATIC,
                               fmt::format("`unroll for`'s {}", why));
    }};

    // An unrolled loop's drivers all run the same number of times
    const auto bound_by{[&](usize n) -> result<void> {
        if (unrolled && length && *length != n) {
            return not_static(fmt::format(
                "driving iterables must all have the same length ({} vs {})", *length, n));
        }
        length = length ? std::min(*length, n) : n;
        return {};
    }};
    const auto known_int{[&](const operand& op) -> result<big_int> {
        if (unrolled && !a_.comptime_value(op)) {
            return not_static("range bounds must be compile-time constant");
        }
        return a_.require_comptime_int(op, src);
    }};
    const auto aliased{[&](usize at) {
        const auto modifier{captures.modifiers[at]};
        return binds[at] && (modifier.is_ref() || modifier.is_ptr());
    }};
    // An unrolled range's bound is a compile-time position, so a call like `count(Fs)` runs again
    const auto bound_value{[&](ref bound) -> result<operand> {
        auto value{TRY(a_.resolve_value(bound, src))};
        if (!unrolled || a_.comptime_value(value)) { return value; }
        auto known{[&] {
            const auto scope{a_.comptime_scope()};
            return a_.reevaluate(bound, src);
        }()};
        if (!known && known.error() == stop::RUNTIME) { return value; }
        return known;
    }};
    for (const auto iterable_ref : iterables) {
        const auto at{sources.size()};
        const auto iterable_inst{as_inst(iterable_ref)};
        if (iterable_inst && a_.mod().tag_of(*iterable_inst) == tag::range) {
            const auto     bounds{bounds_of(a_.mod(), *iterable_inst)};
            range_operands r{};
            r.unrolled = unrolled;
            if (bounds.lo) {
                r.lo.emplace(TRY(bound_value(*bounds.lo)));
                const auto lo_inst{as_inst(*bounds.lo)};
                r.lo_is_literal = lo_inst && a_.mod().tag_of(*lo_inst) == tag::int_value;
            }

            if (bounds.hi) { r.hi.emplace(TRY(bound_value(*bounds.hi))); }
            TRY(check_range_bounds(r, src));
            // An unrolled range between untyped bounds counts in their default type
            const auto untyped{[&](const stdx::option<operand>& bound) {
                return bound && a_.type_of(*bound).get_kind() == types::type_kind::COMPTIME_INT;
            }};
            auto&      elem{
                unrolled && untyped(r.lo) && untyped(r.hi)
                    ? a_.comp_.ctx().default_concrete(a_.builtin(types::type_kind::COMPTIME_INT))
                    : counter_type(r)};
            if (aliased(at)) {
                DISCARD(TRY(for_capture_type(
                    src, at, iterable_ref, captures.modifiers[at], elem, true, false)));
            }

            const auto    start{r.lo ? TRY(known_int(*r.lo)) : big_int{i128{0}}};
            source_values values{.start = start, .descending = false, .elem = &elem};
            if (r.hi) {
                const auto end{TRY(known_int(*r.hi))};
                values.descending = start > end;
                values.range      = known_range(r, bounds.inclusive);
                auto span{values.descending ? start - end : end - start};
                if (bounds.inclusive) { span = span + big_int{i128{1}}; }
                TRY(bound_by(static_cast<usize>(*span.to_u128())));
            } else if (unrolled && sources.empty()) {
                return not_static("driving range must have a compile-time-known upper bound");
            }

            sources.emplace_back(std::move(values));
            continue;
        }

        // An iterator is kept in compile-time memory, which each `next` writes
        if (const auto held{a_.resolve(iterable_ref, src)}; held && !held->is<pack_ref>()) {
            auto& given_type{a_.type_of(*held)};
            if (auto walked{TRY(walked_at(inst, at, given_type))}) {
                auto kept{*held};
                if (!a_.is_comptime()) {
                    const auto scope{a_.comptime_scope()};
                    auto       again{a_.reevaluate(iterable_ref, src)};
                    if (!again && again.error() == stop::RUNTIME) {
                        return not_static("iterator must be known at compile time");
                    }
                    kept = TRY(std::move(again));
                }
                // One the loop's own statement made is walked where it is, and dropped after it
                const bool temporary{a_.is_comptime() && kept.is<comptime_place>() &&
                                     iterable_inst && a_.temps_.contains(*iterable_inst)};
                if (const auto stored{kept.as_opt<comptime_place>()}; stored && !temporary) {
                    kept = a_.load_comptime(*stored);
                }
                if (given_type.get_kind() != types::type_kind::REFERENCE && !temporary) {
                    const auto known{TRY(a_.require_comptime(kept, src))};
                    kept = operand{a_.comp_.new_alloc({
                        .type                = *walked->type,
                        .contents            = {.whole = known, .parts = {}},
                        .frame               = a_.frame_,
                        .runtime_depth       = a_.absolute_runtime_depth(),
                        .keeps_comptime_type = false,
                    })};
                }
                a_.values_.insert_or_assign(*as_inst(walked->cursor), kept);
                walks = true;
                sources.emplace_back<source_values>({.start      = stdx::none,
                                                     .descending = false,
                                                     .elem       = walked->type,
                                                     .walked     = std::move(walked)});
                continue;
            }
        }

        // A `&v` or `^v` capture reaches each element where it lives in compile-time memory
        if (aliased(at)) {
            const bool reads{iterable_inst && a_.mod().tag_of(*iterable_inst) == tag::load};
            const auto in_memory{TRY(a_.comptime_read_place(iterable_ref, src))};
            const auto named{
                in_memory ? operand{*in_memory}
                          : TRY(a_.resolve(reads ? a_.mod().data_of(*iterable_inst).un.operand
                                                 : iterable_ref,
                                           src))};
            const auto held{TRY(items_behind(iterable_ref, item_at(inst, at), named, src))};
            const auto view{TRY(a_.view_of(held, src))};
            const auto elem{view ? stdx::option<types::type&>{*view->elem}
                                 : element_type_of(a_.type_of(held))};
            if (!elem) {
                return not_static("iterable must be a compile-time-known array/slice value");
            }
            // With no items there is nothing a `&mut` capture could write
            const auto items{a_.comptime_value(held)};
            const auto listed{items && !pool.is_type(*items)
                                  ? known_as<ip::aggregate_value>(pool, *items)
                                  : stdx::none};
            const bool empty{listed && listed->elements.empty() && !a_.type_of(held).is_constant()};
            auto&      alias{*TRY(for_capture_type(src,
                                                   at,
                                                   iterable_ref,
                                                   captures.modifiers[at],
                                                   *elem,
                                                   !empty && (!view || !view->is_mutable),
                                                   a_.type_of(held).is_poly()))};
            // A known value nothing writes through gives each element an address that holds it
            if (!view) {
                const auto global{held.as_opt<global_const>()};
                const auto known{global ? stdx::option<ip::index>{global->value}
                                        : a_.comptime_value(held)};
                if (!known) {
                    if (a_.is_comptime()) { return a_.comp_.needs_runtime(a_.u_, src); }
                    return not_static("iterable must be a compile-time-known array/slice value");
                }

                TRY(reject_type_iterable(*known, src));
                const auto count{listed_count(pool, *known).value_or(0)};
                TRY(bound_by(count));
                sources.emplace_back<source_values>({
                    .start      = stdx::none,
                    .descending = false,
                    .elem       = &alias,
                    .read =
                        [&pool, &alias, &of = *elem, list = *known](usize i) -> result<operand> {
                        const auto element{listed_element(pool, list, of, i)};
                        return operand{pool.intern(
                            ip::address_value{.symbol = {}, .pointee = {element}}, alias)};
                    },
                });
                continue;
            }

            TRY(bound_by(static_cast<usize>(view->len)));
            sources.emplace_back<source_values>({
                .start      = stdx::none,
                .descending = false,
                .elem       = &alias,
                .read       = [this, &alias, run = *view](usize i) -> result<operand> {
                    return operand{a_.memory_address(heap_bytes{a_}.view_element(run, i), alias)};
                },
            });
            continue;
        }

        const auto given{TRY(items_behind(
            iterable_ref, item_at(inst, at), TRY(a_.resolve_value(iterable_ref, src)), src))};

        // A pack lists the values it was bound to, which may be runtime ones
        if (const auto pack{given.as_opt<pack_ref>()}) {
            const auto& values{a_.packs_[pack->index]};
            TRY(bound_by(values.size()));
            sources.emplace_back<source_values>({
                .start      = stdx::none,
                .descending = false,
                .elem       = &a_.builtin(types::type_kind::VOID_),
                .read       = [values](usize i) -> result<operand> { return values[i]; },
            });
            continue;
        }

        // A global aggregate is its value here
        const auto global{given.as_opt<global_const>()};
        auto known{global ? stdx::option<ip::index>{global->value} : a_.comptime_value(given)};

        // A container a runtime body built, such as a `[_]type{ ... }` literal, may still fold
        if (!a_.is_comptime() && !known) {
            const auto folded{[&] {
                const auto scope{a_.comptime_scope()};
                return a_.reevaluate(iterable_ref, src);
            }()};
            if (folded) { known = a_.comptime_value(*folded); }
        }

        if (!a_.is_comptime() && !known) {
            return not_static("iterable must be a parameter pack, a compile-time-known range, or "
                              "a compile-time-known array/slice value");
        }

        // A view of compile-time memory iterates the elements it reaches
        if (const auto view{TRY(a_.view_of(given, src))}) {
            TRY(bound_by(static_cast<usize>(view->len)));
            sources.emplace_back<source_values>({
                .start      = stdx::none,
                .descending = false,
                .elem       = view->elem,
                .read       = [this, &src, run = *view](usize i) -> result<operand> {
                    TRY(a_.check_heap_use(a_.comp_.alloc_at(run.array), src));
                    return a_.load_comptime(heap_bytes{a_}.view_element(run, i));
                },
            });
            continue;
        }

        const auto container{known ? *known : TRY(a_.require_comptime(given, src))};
        TRY(reject_type_iterable(container, src));
        const auto count{listed_count(pool, container)};
        const auto type{pool.value_at(container).type};
        const auto elem{type ? element_type_of(*type) : stdx::none};
        if (!unrolled && type && !elem) { return stdx::err{not_iterable(*type, at, src)}; }
        // Nothing was ever written to an array of no items
        const auto array{type ? type->get_data().as_opt<types::array>() : stdx::none};
        const bool none{!count && array && array->len == 0};
        if ((!count && !none) || !elem) {
            return not_static("iterable must be a compile-time-known array/slice value");
        }

        TRY(bound_by(count.value_or(0)));
        sources.emplace_back<source_values>({
            .start      = stdx::none,
            .descending = false,
            .elem       = elem.get(),
            .read       = [&pool, &of = *elem, container](usize i) -> result<operand> {
                return operand{listed_element(pool, container, of, i)};
            },
        });
    }

    if (!length && !walks) {
        if (unrolled) {
            return not_static("driving range must have a compile-time-known upper bound");
        }

        // An open range only counts alongside something that bounds the loop
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_OPEN_RANGE,
                               "An open-ended range loop needs an array or slice iterable to bound "
                               "it, e.g. `for (arr, 0..) |v, i|`");
    }

    // A counter converts as it does at runtime, where an unrolled one keeps its type
    for (usize s{0}; s < sources.size(); ++s) {
        if (!binds[s]) { continue; }
        auto& source{sources[s]};
        if (source.start && !source.range && length && *length > 0) {
            const auto last{*source.start + big_int{static_cast<i128>(*length - 1)}};
            source.range.emplace(value_range{.lo = *source.start, .hi = last});
        }

        if (source.range && !unrolled) {
            a_.counter_ranges_.insert_or_assign(*binds[s], *source.range);
        } else {
            a_.counter_ranges_.erase(*binds[s]);
        }
    }

    const auto owns{
        [&](jump::kind k) { return a_.jump_ && a_.jump_->what == k && a_.jump_->target == inst; }};
    for (usize i{0}; !length || i < *length; ++i) {
        const auto limit{a_.comp_.limits().unroll};
        if (i == limit) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::UNROLLED_LOOP_LIMIT,
                fmt::format("A compile-time loop exceeded its unroll limit of {}; "
                            "raise it with `@setEvalUnrollLimit`",
                            limit));
        }

        // The loop ends with whichever iterable does first
        bool                     ended{false};
        std::vector<walked_item> items;
        for (usize s{0}; s < sources.size(); ++s) {
            auto& source{sources[s]};
            if (!source.walked) { continue; }
            const auto scope{a_.comptime_scope()};
            TRY(advance(*source.walked));
            ended = source.walked->flow->known->is_break;
            // What the others gave this turn goes with the loop
            if (ended) {
                TRY(drop_items(items, src));
                break;
            }
            items.emplace_back(s, &*source.walked);
        }
        if (ended) { break; }

        for (usize s{0}; s < sources.size(); ++s) {
            if (!binds[s]) { continue; }
            const auto& source{sources[s]};
            if (source.walked) {
                TRY(bind_item(inst, s, *binds[s], *source.walked));
                continue;
            }
            if (source.start) {
                const auto step{big_int{static_cast<i128>(i)}};
                const auto current{source.descending ? *source.start - step : *source.start + step};
                a_.values_.insert_or_assign(*binds[s], intern_int(pool, current, *source.elem));
            } else {
                a_.values_.insert_or_assign(*binds[s], TRY(source.read(i)));
                if (keeps(*binds[s])) {
                    TRY(drops{a_}.give_known_item(iterables[s], *source.elem, i));
                }
            }
        }

        open_items(
            inst, a_.u_.source->ast.get_as<ast::for_loop_expr>(*src.as_opt<ast::node_id>()), items);
        const auto close{gsl::finally([&] { a_.subject_scopes_.pop_back(); })};
        DISCARD(TRY(a_.analyze_body(body)));
        if (owns(jump::kind::REPEAT)) {
            a_.jump_.reset();
        } else if (owns(jump::kind::BREAK)) {
            auto value{std::move(*a_.jump_->value)};
            a_.jump_.reset();
            return value;
        } else if (a_.jump_) {
            return a_.void_value();
        }
    }

    return a_.run_block(inst, else_body);
}

auto iteration::for_capture_type(const source&      src,
                                 usize              at,
                                 ref                walked,
                                 ast::type_modifier modifier,
                                 types::type&       elem,
                                 bool               is_const,
                                 bool is_poly) -> result<gsl::not_null<types::type*>> {
    const auto node{src.as_opt<ast::node_id>()};
    ASSERT(node, "a `for` capture is written in the source");

    // Only a named place, field, element or pointee has storage to alias, or what is borrowed
    const auto  held{a_.type_held(walked)};
    const bool  borrows{held && (held->get_kind() == types::type_kind::REFERENCE ||
                                 held->get_kind() == types::type_kind::SLICE)};
    const auto& loop{a_.u_.source->ast.get_as<ast::for_loop_expr>(*node)};
    const auto  iterable{loop.iterables[at]};
    const bool  named{iterable.is<ast::identifier_expr>() || iterable.is<ast::dot_expr>() ||
                      iterable.is<ast::index_expr>() || iterable.is<ast::dereference_expr>()};
    return match{a_}.alias_type(
        modifier,
        *a_.comp_.ctx().pool.with_const(elem, false),
        {.is_const = is_const, .is_addressable = named || borrows, .is_poly = is_poly},
        "array or slice",
        loop.captures[at].payload);
}

auto iteration::index_unrolled(gsl::span<const ref>     iterables,
                               const for_captures&      captures,
                               gsl::span<const inst_id> body,
                               const source&            src) -> void {
    for (usize i{0}; i < iterables.size(); ++i) {
        const auto& bind{captures.binds[i]};
        if (!bind) { continue; }
        const auto elem{[&] -> stdx::option<types::type&> {
            const auto inst{as_inst(iterables[i])};
            if (inst && a_.mod().tag_of(*inst) == tag::range) {
                return a_.builtin(types::type_kind::USIZE);
            }
            const auto held{a_.resolve_value(iterables[i], src)};
            if (!held) { return stdx::none; }
            return element_type_of(a_.type_of(*held));
        }()};
        // The body can't be read with a name in it that stands for nothing
        if (!elem) { return; }

        const auto modifier{captures.modifiers[i]};
        const auto alias{modifier.is_ref() || modifier.is_ptr()
                             ? for_capture_type(src, i, iterables[i], modifier, *elem, false, false)
                             : result<gsl::not_null<types::type*>>{elem.get()}};
        if (!alias) { return; }
        auto value{a_.unjudged_value(std::array{stdx::option<types::type&>{**alias}})};
        if (!value) { return; }
        a_.values_.insert_or_assign(*bind, std::move(*value));
    }
    DISCARD(a_.index_unjudged(body));
}

auto iteration::analyze_for(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    rec.skip_str();
    const auto loop_flags{rec.u32_field()};
    const auto iterables{rec.refs_field()};
    const auto body{rec.body_field()};
    const auto else_body{rec.body_field()};
    const bool unrolled{(loop_flags & flags::UNROLL) != 0};

    // The names the body binds, by the iterable each comes from
    std::vector<stdx::option<inst_id>> binds(iterables.size());
    std::vector<ast::type_modifier>    modifiers(iterables.size());
    for (const auto i : body) {
        if (a_.mod().tag_of(i) != tag::bind) { continue; }
        record_reader b{a_.record(i)};

        // `|_|` binds nothing
        if (b.str_field() == "_") { continue; }
        const auto               slot{b.u32_field()};
        const ast::type_modifier modifier{u64{b.u32_field()}};
        if (slot >= binds.size()) { continue; }
        binds[slot]     = i;
        modifiers[slot] = modifier;
    }

    // An unrolled loop runs its body once per element where it stands, at runtime too
    if (a_.is_comptime()) {
        auto ran{
            run_for(inst, iterables, {.binds = binds, .modifiers = modifiers}, body, else_body)};
        if (ran || !a_.comp_.indexes_branches()) { return ran; }
        index_unrolled(iterables, {.binds = binds, .modifiers = modifiers}, body, src);
        return a_.void_value();
    }
    if (unrolled) {
        // A body only indexed leaves the loop as its copies do
        const auto unrolled_guard{a_.unrolling(inst)};
        auto       ran{
            run_for(inst, iterables, {.binds = binds, .modifiers = modifiers}, body, else_body)};
        if (ran || !a_.comp_.checking_bounds()) { return ran; }
        index_unrolled(iterables, {.binds = binds, .modifiers = modifiers}, body, src);
        return a_.void_value();
    }

    const auto branch{a_.runtime_branch()};

    // A `&v` or `^v` capture's type, checked against where its element lives
    std::vector<stdx::option<types::type&>> alias_types(iterables.size());
    const auto                              check_alias{
        [&](usize at, types::type& elem, bool is_const, bool is_poly) -> result<void> {
            const auto modifier{modifiers[at]};
            if (!binds[at] || (!modifier.is_ref() && !modifier.is_ptr())) { return {}; }
            alias_types[at].emplace(
                *TRY(for_capture_type(src, at, iterables[at], modifier, elem, is_const, is_poly)));
            return {};
        }};

    auto&                 usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&                 bool_type{a_.builtin(types::type_kind::BOOL)};
    auto&                 pool{a_.comp_.constants()};
    std::vector<iterable> infos;

    // An open range only counts alongside something that bounds the loop
    const bool unbounded{std::ranges::all_of(iterables, [&](ref r) {
        const auto inst{as_inst(r)};
        return inst && a_.mod().tag_of(*inst) == tag::range && !bounds_of(a_.mod(), *inst).hi;
    })};
    if (unbounded) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_OPEN_RANGE,
                               "An open-ended range loop needs an array or slice iterable to bound "
                               "it, e.g. `for (arr, 0..) |v, i|`");
    }

    // Open ranges' known starts, and the length of an array they run alongside
    std::vector<std::pair<usize, big_int>> open_starts;
    stdx::option<usize>                    array_len;
    // The iterators among them, by position
    std::vector<std::pair<usize, walked_iterator>> walked_iterators;
    const auto                                     walked_in{[&](usize at) {
        return std::ranges::find(walked_iterators, at, &std::pair<usize, walked_iterator>::first);
    }};
    for (const auto iterable_ref : iterables) {
        const auto iterable_inst{as_inst(iterable_ref)};
        if (iterable_inst && a_.mod().tag_of(*iterable_inst) == tag::range) {
            const auto     bounds{bounds_of(a_.mod(), *iterable_inst)};
            range_operands r{};
            if (bounds.lo) {
                r.lo.emplace(TRY(a_.resolve_value(*bounds.lo, src)));
                const auto lo_inst{as_inst(*bounds.lo)};
                r.lo_is_literal = lo_inst && a_.mod().tag_of(*lo_inst) == tag::int_value;
            }

            if (bounds.hi) { r.hi.emplace(TRY(a_.resolve_value(*bounds.hi, src))); }
            TRY(check_range_bounds(r, src));
            auto& elem{counter_type(r)};
            TRY(check_alias(infos.size(), elem, true, false));
            const auto convert{[&](const operand& bound) -> result<gir::value> {
                const auto coerced{
                    TRY(a_.coerce_to(bound, elem, src, {.what = use_site::kind::STORE}))};
                return a_.as_runtime(coerced, src);
            }};
            const auto start{r.lo ? TRY(convert(*r.lo)) : a_.usize_constant(0)};
            const auto end{r.hi ? TRY(convert(*r.hi)) : a_.usize_constant(0)};
            const auto slot{a_.builder_.emit_alloca(elem)};
            a_.builder_.emit_store(slot, start);
            if (!r.hi) {
                const auto lo_index{r.lo ? a_.comptime_value(*r.lo) : stdx::none};
                const auto lo{lo_index ? int_of(pool, *lo_index)
                                       : stdx::option<big_int>{big_int{i128{0}}}};
                if (lo) { open_starts.emplace_back(infos.size(), *lo); }
            }

            stdx::option<gir::value> descending;
            if (r.hi) {
                descending.emplace(
                    a_.builder_.emit_binary(instruction_kind::GT, start, end, bool_type),
                    bool_type);
            }

            infos.emplace_back<iterable>({
                .is_range   = true,
                .inclusive  = bounds.inclusive,
                .open_upper = !r.hi,
                .counter    = gir::value{slot, elem},
                .elem       = &elem,
                .end        = end,
                .descending = descending,
                .container  = {},
                .is_slice   = false,
                .values     = known_range(r, bounds.inclusive),
            });
            continue;
        }

        // An element or field is iterated where it's stored, so a reference capture writes it
        const auto [container,
                    borrowed]{TRY(container_of(iterable_ref, item_at(inst, infos.size()), src))};
        auto& container_type{*container.address.type};
        auto& ctx{a_.comp_.ctx()};

        // An iterator is advanced where the loop keeps it, or where the reference it was given goes
        if (auto walked{TRY(walked_at(inst, infos.size(), container_type))}) {
            auto&      cursor_type{ctx.get_reference(types::mut::MUTABLE, *walked->type)};
            const bool lent{container_type.get_kind() == types::type_kind::REFERENCE};
            const auto cursor{
                lent
                    ? gir::value{a_.builder_.emit_load(container.address, cursor_type), cursor_type}
                    : gir::value{container.address.data, cursor_type}};
            a_.values_.insert_or_assign(*as_inst(walked->cursor), operand{cursor});
            infos.emplace_back<iterable>({
                .is_range   = false,
                .inclusive  = false,
                .open_upper = false,
                .counter    = {},
                .elem       = walked->type,
                .end        = {},
                .descending = stdx::none,
                .container  = cursor,
                .is_slice   = false,
            });
            walked_iterators.emplace_back(infos.size() - 1, std::move(*walked));
            continue;
        }

        const auto index_slot{a_.builder_.emit_alloca(usize_type)};
        a_.builder_.emit_store(index_slot, a_.usize_constant(0));
        if (const auto arr{container_type.get_data().as_opt<types::array>()}) {
            array_len = arr->len.known();
            infos.emplace_back<iterable>({
                .is_range   = false,
                .inclusive  = false,
                .open_upper = false,
                .counter    = gir::value{index_slot, usize_type},
                .elem       = &element_view(ctx, arr->underlying, !container.is_mutable),
                .end        = a_.length_constant(arr->len),
                .descending = stdx::none,
                .container  = container.address,
                .is_slice   = false,
            });
        } else if (const auto s{container_type.get_data().as_opt<types::slice>()}) {
            const auto len_slot{a_.builder_.emit_get_element_ptr(
                container.address, {a_.usize_constant(SLICE_LEN_FIELD)}, usize_type)};
            const auto len{a_.builder_.emit_load(gir::value{len_slot, usize_type}, usize_type)};
            infos.emplace_back<iterable>({
                .is_range   = false,
                .inclusive  = false,
                .open_upper = false,
                .counter    = gir::value{index_slot, usize_type},
                .elem       = &element_view(ctx, s->underlying, container_type.is_constant()),
                .end        = gir::value{len, usize_type},
                .descending = stdx::none,
                .container  = container.address,
                .is_slice   = true,
            });
        } else {
            if (container_type.is_poison()) { return stdx::err{stop::POISON}; }
            return stdx::err{not_iterable(container_type, infos.size(), src)};
        }

        // An array's elements are as writable as its place, a slice's as the slice says
        const auto at{infos.size() - 1};
        const bool read_only{infos.back().is_slice ? container_type.is_constant()
                                                   : !container.is_mutable};
        TRY(check_alias(
            at, *infos.back().elem, read_only, container.poly || container_type.is_poly()));
        if (!borrowed && binds[at] && keeps(*binds[at]) && !alias_types[at] &&
            !infos.back().is_slice && drops{a_}.gives_items(iterable_ref, *infos.back().elem)) {
            const gir::value given{a_.builder_.emit_alloca(usize_type), usize_type};
            a_.builder_.emit_store(given, a_.usize_constant(0));
            a_.given_items_.insert_or_assign(*iterable_inst, given);
        }
    }

    // An open range alongside an array takes no more values than the array has
    if (array_len && *array_len > 0) {
        for (const auto& [at, lo] : open_starts) {
            infos[at].values =
                value_range{.lo = lo, .hi = lo + big_int{static_cast<i128>(*array_len - 1)}};
        }
    }

    const auto cond_seg{a_.new_segment()};
    const auto body_seg{a_.new_segment()};
    const auto step_seg{a_.new_segment()};
    const auto else_seg{else_body.empty() ? stdx::none
                                          : stdx::option<gir::segment_id>{a_.new_segment()}};
    const auto exit{a_.new_segment()};
    a_.emit_goto(cond_seg);
    a_.targets_.emplace_back<target>(
        {.inst = inst, .exit = exit, .repeat = step_seg, .arrivals = {}});
    const auto pop{gsl::finally([this] { a_.targets_.pop_back(); })};

    // Each iterable with an end of its own has to stay within it
    a_.switch_to(cond_seg);
    stdx::option<gir::value> cond;
    for (usize i{0}; i < infos.size(); ++i) {
        const auto& info{infos[i]};
        if (info.is_range && (info.open_upper || info.inclusive)) { continue; }
        if (walked_in(i) != walked_iterators.end()) { continue; }
        const auto current{a_.builder_.emit_load(info.counter, *info.counter.type)};
        const auto within{
            a_.builder_.emit_binary(info.is_range ? instruction_kind::NE : instruction_kind::LT,
                                    gir::value{current, *info.counter.type},
                                    info.end,
                                    bool_type)};
        cond = cond ? gir::value{a_.builder_.emit_binary(instruction_kind::AND,
                                                         *cond,
                                                         gir::value{within, bool_type},
                                                         bool_type),
                                 bool_type}
                    : gir::value{within, bool_type};
    }

    const auto done{else_seg.value_or(exit)};
    // Iterators go last, so none gives up an item the turn doesn't take
    std::vector<walked_item> items;
    const auto               first{walked_iterators.empty() ? body_seg : a_.new_segment()};
    a_.builder_.emit_cond_goto(
        cond.value_or(a_.constant(pool.intern(true, bool_type), bool_type)), first, done);
    for (usize i{0}; i < walked_iterators.size(); ++i) {
        if (i == 0) { a_.switch_to(first); }
        auto& walked{walked_iterators[i].second};
        TRY(advance(walked));
        const auto next{i + 1 < walked_iterators.size() ? a_.new_segment() : body_seg};
        const bool holds{
            std::ranges::any_of(items, [](const walked_item& w) { return w.second->owned; })};
        const auto over{holds ? a_.new_segment() : done};
        a_.builder_.emit_cond_goto(walked.flow->is_break, over, next);
        // What the others gave this turn goes with the loop
        if (holds) {
            a_.switch_to(over);
            TRY(drop_items(items, src));
            a_.emit_goto(done);
        }
        items.emplace_back(walked_iterators[i].first, &walked);
        if (next != body_seg) { a_.switch_to(next); }
    }

    a_.switch_to(body_seg);
    for (usize i{0}; i < infos.size(); ++i) {
        if (!binds[i]) { continue; }
        if (const auto walked{walked_in(i)}; walked != walked_iterators.end()) {
            TRY(bind_item(inst, i, *binds[i], walked->second));
            continue;
        }
        const auto& info{infos[i]};
        // A pointer or slice element is read as it is, since its `mut` is about what it reaches
        auto& read_only{element_view(a_.comp_.ctx(), *info.elem, true)};
        if (info.is_range) {
            // The counter changes in the step, so the body reads a snapshot of it
            const auto current{a_.builder_.emit_load(info.counter, *info.elem)};
            const auto snapshot{a_.builder_.emit_alloca(*info.elem)};
            a_.builder_.emit_store(snapshot, gir::value{current, *info.elem}).is_initializer = true;
            a_.values_.insert_or_assign(*binds[i],
                                        slot_value{.address    = gir::value{snapshot, read_only},
                                                   .type       = &read_only,
                                                   .is_mutable = false,
                                                   .range      = info.values});
            continue;
        }

        const auto index{a_.builder_.emit_load(info.counter, usize_type)};
        gir::value base{info.container};
        if (info.is_slice) {
            const auto& s{info.container.type->get_data().as<types::slice>()};
            auto&       ptr_type{a_.comp_.ctx().get_slot_pointer(
                info.container.type->is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE,
                s.underlying)};
            const auto  ptr_slot{a_.builder_.emit_get_element_ptr(
                info.container, {a_.usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
            base = gir::value{a_.builder_.emit_load(gir::value{ptr_slot, ptr_type}, ptr_type),
                              ptr_type};
        }

        const auto at{
            a_.builder_.emit_get_element_ptr(base, {gir::value{index, usize_type}}, read_only)};

        // An alias holds the element's address, a value capture reads where it lives
        if (const auto alias{alias_types[i]}) {
            const auto slot{a_.builder_.emit_alloca(*alias)};
            a_.builder_.emit_store(slot, gir::value{at, *alias}).is_initializer = true;
            a_.values_.insert_or_assign(
                *binds[i], slot_value{.address = gir::value{slot, *alias}, .type = alias.get()});
            continue;
        }

        a_.values_.insert_or_assign(
            *binds[i], slot_value{.address = gir::value{at, read_only}, .type = &read_only});
        // The body owns the item from here on, and the array only those after it
        if (const auto given{a_.given_items_.find(*as_inst(iterables[i]))};
            given != a_.given_items_.end()) {
            const auto count{a_.builder_.emit_binary(instruction_kind::ADD,
                                                     gir::value{index, usize_type},
                                                     a_.usize_constant(1),
                                                     usize_type)};
            a_.builder_.emit_store(given->second, gir::value{count, usize_type});
        }
    }

    open_items(
        inst, a_.u_.source->ast.get_as<ast::for_loop_expr>(*src.as_opt<ast::node_id>()), items);
    {
        const auto close{gsl::finally([&] { a_.subject_scopes_.pop_back(); })};
        DISCARD(TRY(a_.analyze_body(body)));
    }
    if (!a_.terminated()) { a_.emit_goto(step_seg); }

    a_.switch_to(step_seg);
    for (usize i{0}; i < infos.size(); ++i) {
        if (walked_in(i) != walked_iterators.end()) { continue; }
        const auto& info{infos[i]};
        if (!info.is_range) {
            const auto current{a_.builder_.emit_load(info.counter, usize_type)};
            const auto next{a_.builder_.emit_binary(instruction_kind::ADD,
                                                    gir::value{current, usize_type},
                                                    a_.usize_constant(1),
                                                    usize_type)};
            a_.builder_.emit_store(info.counter, gir::value{next, usize_type});
            continue;
        }

        auto&      elem{*info.elem};
        const auto current{a_.builder_.emit_load(info.counter, elem)};

        // `lo..=hi` ends on `hi` itself, which may be its type's largest value
        if (info.inclusive) {
            const auto at_end{a_.builder_.emit_binary(
                instruction_kind::EQ, gir::value{current, elem}, info.end, bool_type)};
            const auto step_on{a_.new_segment()};
            a_.builder_.emit_cond_goto(gir::value{at_end, bool_type}, done, step_on);
            a_.switch_to(step_on);
        }

        const auto one{a_.constant(pool.intern(i64{1}, elem), elem)};
        const auto advance{[&](instruction_kind kind) {
            const auto next{a_.builder_.emit_binary(kind, gir::value{current, elem}, one, elem)};
            a_.builder_.emit_store(info.counter, gir::value{next, elem});
        }};
        if (!info.descending) {
            advance(instruction_kind::ADD);
            continue;
        }

        const auto down{a_.new_segment()};
        const auto up{a_.new_segment()};
        const auto stepped{a_.new_segment()};
        a_.builder_.emit_cond_goto(*info.descending, down, up);
        a_.switch_to(down);
        advance(instruction_kind::SUB);
        a_.emit_goto(stepped);
        a_.switch_to(up);
        advance(instruction_kind::ADD);
        a_.emit_goto(stepped);
        a_.switch_to(stepped);
    }

    if (!a_.terminated()) { a_.emit_goto(cond_seg); }

    stdx::option<incoming> normal;
    if (else_seg) {
        a_.switch_to(*else_seg);
        const auto out{TRY(a_.analyze_body(else_body))};
        if (out.yielded && !a_.terminated()) {
            normal.emplace(a_.builder_.get_segment()->get_id(), *out.yielded, src);
            a_.emit_goto(exit);
        }
    }

    auto arrivals{a_.targets_.back().arrivals};
    if (normal) { arrivals.emplace_back<incoming>(std::move(*normal)); }
    if (arrivals.empty() && !else_seg) {
        a_.switch_to(exit);
        return a_.void_value();
    }

    return a_.finish_merge(arrivals, exit, src);
}

} // namespace ghoti::sema::analysis
