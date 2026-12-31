#include "vectors.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "addresses.hh"
#include "arith.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/semantics.hh"
#include "heap_bytes.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "syntax/builtins.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/vectors.hh"

namespace ghoti::sema::analysis {

auto vectors::vector_read(types::type& type) -> stdx::option<types::type&> {
    const auto pointee{type.get_kind() == types::type_kind::REFERENCE ? types::pointee_of(type)
                                                                      : stdx::none};
    auto&      read{pointee ? *pointee : type};
    return types::is_vector(read) ? stdx::option<types::type&>{read} : stdx::none;
}

auto vectors::lanes_of(const operand& op, const types::element_count& len)
    -> stdx::option<std::vector<ip::index>> {
    const auto known{a_.built_value(op)};
    if (!known) { return stdx::none; }
    const auto& data{a_.comp_.constants().value_at(*known).data};
    const auto  agg{data.as_opt<ip::aggregate_value>()};
    if (!agg || len != types::element_count{agg->elements.size()}) { return stdx::none; }
    std::vector<ip::index> lanes;
    for (const auto element : agg->elements) {
        if (!element) { return stdx::none; }
        lanes.emplace_back(*element);
    }
    return lanes;
}

namespace {

// The longest array whose `@splat` is written out element by element at compile time
constexpr u64 MAX_KNOWN_SPLAT{u64{1} << 24};

} // namespace

auto vectors::splat(const operand& scalar, types::type& vector, const source& src)
    -> result<operand> {
    const auto& vec{*types::vector_of(vector)};
    const auto  lane{
        TRY(a_.coerce_to(scalar, vec.underlying, src, {.what = use_site::kind::STORE}))};
    const auto len{vec.len.known()};
    if (const auto known{a_.comptime_value(lane)}; known && len) {
        return operand{a_.comp_.constants().intern(
            ip::aggregate_value{std::vector<stdx::option<ip::index>>(*len, *known)}, vector)};
    }

    TRY(a_.require_runtime(src));
    const auto value{TRY(a_.as_runtime(lane, src))};
    return operand{gir::value{
        a_.builder_.emit_vector_op(gir::instruction_kind::SPLAT, {value}, vector), vector}};
}

auto vectors::splat_array(const operand& scalar, types::type& array, const source& src)
    -> result<operand> {
    const auto& arr{array.get_data().as<types::array>()};
    auto&       elem{arr.underlying};
    const auto  value{TRY(a_.coerce_to(scalar, elem, src, {.what = use_site::kind::STORE}))};
    const auto  len{arr.len.known()};
    // A large one is filled where it runs, as with a value only known there
    const bool large{len && *len > MAX_KNOWN_SPLAT};
    const bool runs{a_.gir_fn_ && !a_.is_comptime()};
    if (const auto known{a_.comptime_value(value)}; known && !(large && runs)) {
        if (!len) { return operand{a_.comp_.constants().intern(ip::undefined_value{}, array)}; }
        if (large) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("`@splat` of {} elements is too many to know at compile time, where "
                            "{} is the most; fill it when the program runs",
                            *len,
                            MAX_KNOWN_SPLAT));
        }
        return operand{a_.comp_.constants().intern(
            ip::aggregate_value{std::vector<stdx::option<ip::index>>(*len, *known)}, array)};
    }

    // A runtime value is stored into each element in turn
    TRY(a_.require_runtime(src));
    const auto fill{TRY(a_.as_runtime(value, src))};
    const auto slot{a_.builder_.emit_alloca(array)};
    fill_array(slot, array, fill);
    end_array(slot, array);
    return operand{gir::value{a_.builder_.emit_load(slot, array), array}};
}

auto vectors::end_array(gir::local_id slot, types::type& array) -> void {
    const auto& arr{array.get_data().as<types::array>()};
    if (!arr.null_terminated) { return; }
    const auto at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, array}, {a_.length_constant(arr.len)}, arr.underlying)};
    const auto zero{a_.comp_.constants().intern(ip::zero_value{}, arr.underlying)};
    a_.builder_.emit_store(gir::value{at, arr.underlying}, a_.constant(zero, arr.underlying))
        .is_initializer = true;
}

auto vectors::fill_array(gir::local_id slot, types::type& array, const gir::value& fill) -> void {
    const auto& arr{array.get_data().as<types::array>()};
    auto&       elem{arr.underlying};
    auto&       usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&       bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto  counter{a_.builder_.emit_alloca(usize_type)};
    a_.builder_.emit_store(counter, a_.usize_constant(0)).is_initializer = true;

    const auto cond_seg{a_.new_segment()};
    const auto body_seg{a_.new_segment()};
    const auto exit{a_.new_segment()};
    a_.emit_goto(cond_seg);
    a_.switch_to(cond_seg);
    const auto current{a_.builder_.emit_load(counter, usize_type)};
    const auto within{a_.builder_.emit_binary(gir::instruction_kind::LT,
                                              gir::value{current, usize_type},
                                              a_.length_constant(arr.len),
                                              bool_type)};
    a_.builder_.emit_cond_goto(gir::value{within, bool_type}, body_seg, exit);

    a_.switch_to(body_seg);
    const auto index{a_.builder_.emit_load(counter, usize_type)};
    const auto at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, array}, {gir::value{index, usize_type}}, elem)};
    a_.builder_.emit_store(gir::value{at, elem}, fill);
    const auto next{a_.builder_.emit_binary(gir::instruction_kind::ADD,
                                            gir::value{index, usize_type},
                                            a_.usize_constant(1),
                                            usize_type)};
    a_.builder_.emit_store(counter, gir::value{next, usize_type});
    a_.emit_goto(cond_seg);

    a_.switch_to(exit);
}

auto vectors::vector_operand(const operand&              op,
                             types::type&                lane,
                             const types::element_count& len,
                             const source&               src) -> result<operand> {
    auto&      shape{a_.comp_.ctx().get_vector(types::mut::CONSTANT, len, lane)};
    const auto read{TRY(a_.read_through_reference(op, src))};
    if (vector_read(a_.type_of(read)) || read.is<anon_init>()) {
        return a_.coerce_to(read, shape, src, {.what = use_site::kind::STORE});
    }

    // A scalar is broadcast to every lane, so it has to fit one
    const auto attempt{a_.comp_.speculate()};
    auto       broadcast{splat(read, shape, src)};
    // An integer literal that doesn't fit a lane says so in its own words
    if (!broadcast && broadcast.error() == stop::POISON && !a_.type_of(read).is_poison() &&
        a_.type_of(read).get_kind() != types::type_kind::COMPTIME_INT) {
        a_.comp_.abandon(attempt);
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("'{}' does not broadcast to the lanes of '{}'",
                                           a_.comp_.ctx().type_display_name(a_.type_of(read)),
                                           a_.comp_.ctx().type_display_name(shape)));
    }
    return broadcast;
}

auto vectors::runtime_lanes(const operand& given, const operand& widened, const source& src)
    -> result<gir::value> {
    const auto read{TRY(a_.read_through_reference(given, src))};
    auto&      shape{a_.type_of(widened)};
    if (vector_read(a_.type_of(read)) || read.is<anon_init>() || !a_.comptime_value(widened)) {
        return a_.as_runtime(widened, src);
    }

    // A known scalar is splat at runtime
    const auto lane{TRY(a_.coerce_to(
        read, types::vector_of(shape)->underlying, src, {.what = use_site::kind::STORE}))};
    const auto value{TRY(a_.as_runtime(lane, src))};
    return gir::value{a_.builder_.emit_vector_op(gir::instruction_kind::SPLAT, {value}, shape),
                      shape};
}

auto vectors::remember_built(const gir::value& built, ip::index known) -> void {
    if (const auto local{built.data.as_opt<gir::local_id>()}; local && local->is_temp()) {
        a_.built_values_.insert_or_assign(
            local->get_index(),
            built_temp{.fn = a_.gir_fn_ ? &*a_.gir_fn_ : nullptr, .value = known});
    }
}

auto analyzer::built_value(const operand& op) const -> stdx::option<ip::index> {
    if (const auto known{comptime_value(op)}) { return known; }
    if (const auto slot{op.as_opt<slot_value>()}) {
        return slot->known ? slot->known : slot->built;
    }
    const auto value{op.as_opt<gir::value>()};
    const auto local{value ? value->data.as_opt<gir::local_id>() : stdx::none};
    if (!local || !local->is_temp()) { return stdx::none; }
    const auto found{built_values_.find(local->get_index())};
    if (found == built_values_.end() || !gir_fn_ || found->second.fn != &*gir_fn_) {
        return stdx::none;
    }

    return found->second.value;
}

auto vectors::bind_known_vector(ip::index known, const source& src) -> result<operand> {
    const auto built{TRY(a_.as_runtime(operand{known}, src))};
    remember_built(built, known);
    return operand{built};
}

auto vectors::coerce_vector(const operand&     op,
                            const types::type& from,
                            types::type&       target,
                            const source&      src) -> result<stdx::option<operand>> {
    auto&      pool{a_.comp_.constants()};
    const auto to_vec{types::vector_of(target)};
    const auto from_vec{types::vector_of(from)};

    // A list of lanes becomes the vector holding them
    if (const auto init{op.as_opt<anon_init>()}; init && to_vec) {
        if (a_.mod().tag_of(init->inst) != tag::init_array) { return stdx::option<operand>{}; }
        auto rec{a_.record(init->inst)};
        rec.skip_ref();
        const auto lanes{rec.refs_field()};
        const auto wanted{to_vec->len.known()};
        if (wanted && lanes.size() != *wanted) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("A vector of {} lanes needs {} values; found {}",
                                               *wanted,
                                               *wanted,
                                               lanes.size()));
        }

        std::vector<operand> values;
        bool                 known{true};
        for (const auto lane : lanes) {
            const auto given{TRY(a_.resolve_value(lane, src))};
            values.emplace_back(
                TRY(a_.coerce_to(given, to_vec->underlying, src, {.what = use_site::kind::STORE})));
            known = known && a_.comptime_value(values.back()).has_value();
        }

        if (known) {
            std::vector<stdx::option<ip::index>> elements;
            elements.reserve(values.size());
            for (const auto& value : values) { elements.emplace_back(*a_.comptime_value(value)); }
            return stdx::option<operand>{
                operand{pool.intern(ip::aggregate_value{std::move(elements)}, target)}};
        }

        // Each lane is inserted into the vector in turn
        TRY(a_.require_runtime(src));
        gir::value vec{a_.constant(pool.intern(ip::undefined_value{}, target), target)};
        for (usize i{0}; i < values.size(); ++i) {
            const auto lane{TRY(a_.as_runtime(values[i], src))};
            vec = gir::value{a_.builder_.emit_vector_op(gir::instruction_kind::INSERT_LANE,
                                                        {vec, a_.usize_constant(i), lane},
                                                        target),
                             target};
        }
        return stdx::option<operand>{operand{vec}};
    }

    // Vectors of one shape differ only in their qualifiers
    if (to_vec && from_vec) {
        if (to_vec->len != from_vec->len ||
            !types::is_same_unqualified(to_vec->underlying, from_vec->underlying)) {
            return stdx::option<operand>{};
        }

        if (const auto known{a_.comptime_value(op)}) {
            const auto data{pool.value_at(*known).data};
            return stdx::option<operand>{operand{pool.intern(data, target)}};
        }

        TRY(a_.require_runtime(src));
        const auto value{TRY(a_.as_runtime(op, src))};
        return stdx::option<operand>{operand{gir::value{value.data, target}}};
    }

    // An array and a vector of the same lanes convert into each other by value
    if (types::is_array_vector_pair(from, target)) {
        const auto slot{op.as_opt<slot_value>()};
        const auto known{slot && slot->known ? slot->known : a_.comptime_value(op)};
        if (known && (a_.is_comptime() || !a_.gir_fn_)) {
            const auto data{pool.value_at(*known).data};
            return stdx::option<operand>{operand{pool.intern(data, target)}};
        }

        // A known value is still repacked at runtime
        TRY(a_.require_runtime(src));
        const auto       built{a_.built_value(op)};
        const auto       value{TRY(a_.as_runtime(op, src))};
        const gir::value repacked{
            a_.builder_.emit_vector_op(gir::instruction_kind::REPACK, {value}, target), target};
        if (built) { remember_built(repacked, pool.intern(pool.value_at(*built).data, target)); }
        return stdx::option<operand>{operand{repacked}};
    }

    return stdx::option<operand>{};
}

auto vectors::vector_binary(const binary_info& info,
                            const operand&     lhs,
                            const operand&     rhs,
                            const source&      src) -> result<operand> {
    auto&      ctx{a_.comp_.ctx()};
    auto&      pool{a_.comp_.constants()};
    const auto lhs_shape{vector_read(a_.type_of(lhs))};
    const auto rhs_shape{vector_read(a_.type_of(rhs))};
    const auto lhs_vec{lhs_shape ? types::vector_of(*lhs_shape) : stdx::none};
    const auto rhs_vec{rhs_shape ? types::vector_of(*rhs_shape) : stdx::none};
    if (lhs_vec && rhs_vec &&
        (lhs_vec->len != rhs_vec->len ||
         !types::is_same_unqualified(lhs_vec->underlying, rhs_vec->underlying))) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            fmt::format("Vector operands need the same lanes; found '{}' and '{}'",
                        ctx.type_display_name(a_.type_of(lhs)),
                        ctx.type_display_name(a_.type_of(rhs))));
    }

    // A scalar takes the vector side's lanes
    const auto len{lhs_vec ? lhs_vec->len : rhs_vec->len};
    auto&      lane{lhs_vec ? lhs_vec->underlying : rhs_vec->underlying};
    const bool applies{info.cls == op_class::SHIFT     ? is_int_like(lane)
                       : info.cls == op_class::BITWISE ? is_int_like(lane) || is_bool(lane)
                                                       : true};
    if (!applies) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("Lanes of type '{}' have no bits to {}",
                                           ctx.type_display_name(lane),
                                           info.cls == op_class::SHIFT ? "shift" : "combine"));
    }
    const auto l{TRY(vector_operand(lhs, lane, len, src))};
    // A known vector is built before a runtime scalar is broadcast against it
    stdx::option<gir::value> built_l;
    if (!rhs_vec && !rhs.is<anon_init>() && !a_.comptime_value(rhs) && lanes_of(l, len)) {
        TRY(a_.require_runtime(src));
        built_l = TRY(runtime_lanes(lhs, l, src));
    }
    const auto r{TRY(vector_operand(rhs, lane, len, src))};
    const bool is_comparison{info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING};
    auto&      shape{ctx.get_vector(types::mut::CONSTANT, len, lane)};
    auto&      result_type{is_comparison ? ctx.with_lane(shape, a_.builtin(types::type_kind::BOOL))
                                         : shape};

    // A known amount that is too wide for the lanes faults whatever is shifted
    const auto known_l{lanes_of(l, len)};
    const auto known_r{lanes_of(r, len)};
    if (info.cls == op_class::SHIFT && known_r && !info.wrapping && !info.saturating &&
        types::is_integer(lane.get_kind())) {
        const auto domain{a_.domain_of(lane)};
        for (const auto amount : *known_r) {
            const auto exact{int_of(pool, amount)};
            const auto small{exact ? exact->to_i128() : stdx::none};
            if (!small) { continue; }
            const auto probe{
                gir::semantics::fold_int_shift(gir::semantics::int_op::SHL, domain, 0, *small)};
            if (!probe) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::COMPTIME_EVALUATION_FAILED,
                    gir::semantics::describe(probe.error(), domain, ctx.type_display_name(lane)));
            }
        }
    }

    // Known lanes fold one at a time, and a lane that doesn't is left to the runtime
    if (known_l && known_r) {
        std::vector<stdx::option<ip::index>> elements;
        for (usize i{0}; i < known_l->size(); ++i) {
            const auto folded{TRY(arith{a_}.fold_binary(
                info, lane, operand{(*known_l)[i]}, operand{(*known_r)[i]}, src))};
            const auto value{folded ? a_.comptime_value(*folded) : stdx::none};
            if (!value) { break; }
            elements.emplace_back(*value);
        }

        if (elements.size() == known_l->size()) {
            return operand{pool.intern(ip::aggregate_value{std::move(elements)}, result_type)};
        }
        if (a_.is_comptime() || !a_.gir_fn_) { return a_.comp_.needs_runtime(a_.u_, src); }
    }

    TRY(a_.require_runtime(src));
    const auto lv{built_l ? *built_l : TRY(runtime_lanes(lhs, l, src))};
    const auto rv{TRY(runtime_lanes(rhs, r, src))};
    if (is_comparison) {
        return gir::value{a_.builder_.emit_binary(info.kind, lv, rv, result_type), result_type};
    }

    const auto op{gir::semantics::int_op_of(info.kind, info.wrapping, info.saturating)};
    const bool checked{op && arith{a_}.checks_overflow(*op, lane)};
    return gir::value{
        a_.builder_.emit_binary(info.kind, lv, rv, result_type, checked, info.saturating),
        result_type};
}

auto vectors::vector_unary(tag t, const operand& value, const source& src) -> result<operand> {
    auto       read{TRY(a_.read_through_reference(value, src))};
    auto&      type{a_.type_of(read)};
    const auto vec{*types::vector_of(type)};
    auto&      lane{vec.underlying};
    const bool fits{[&] {
        switch (t) {
        case tag::pos:
        case tag::neg:
        case tag::neg_wrap: return types::is_numeric(lane.get_kind());
        case tag::bit_not:  return is_int_like(lane);
        case tag::bool_not: return is_bool(lane);
        default:            return false;
        }
    }()};
    if (!fits) {
        const auto op{[&] -> std::string_view {
            switch (t) {
            case tag::pos:      return "+";
            case tag::neg:      return "-";
            case tag::neg_wrap: return "-%";
            case tag::bit_not:  return "~";
            default:            return "!";
            }
        }()};
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("Operator '{}' cannot be applied to type '{}'",
                                           op,
                                           a_.comp_.ctx().type_display_name(type)));
    }
    if (t == tag::pos) { return read; }

    // Known lanes fold one at a time, any that doesn't leaving the whole vector to runtime
    if (const auto lanes{lanes_of(read, vec.len)}) {
        std::vector<stdx::option<ip::index>> elements;
        for (const auto known : *lanes) {
            const auto folded{arith{a_}.fold_unary(t, operand{known}, lane)};
            const auto index{folded ? a_.comptime_value(*folded) : stdx::none};
            if (!index) { break; }
            elements.emplace_back(*index);
        }

        if (elements.size() == lanes->size()) {
            return operand{
                a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type)};
        }
    }

    TRY(a_.require_runtime(src));
    const auto v{TRY(a_.as_runtime(read, src))};
    auto&      result_type{*v.type};
    using gir::instruction_kind;
    if (t == tag::bool_not) {
        return gir::value{a_.builder_.emit_unary(instruction_kind::NOT, v, result_type),
                          result_type};
    }

    if (t == tag::bit_not) {
        return gir::value{a_.builder_.emit_unary(instruction_kind::BITNOT, v, result_type),
                          result_type};
    }

    // `NEG` is signed-only, so an unsigned `-%v` is the wrapping `0 -% v` it means
    if (types::is_integer(lane.get_kind()) && !types::is_signed_integer(lane)) {
        if (t != tag::neg_wrap) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::OPERATOR_TYPE_MISMATCH,
                fmt::format("Negating '{}' overflows for every lane but zero; use "
                            "`-%` to wrap",
                            a_.comp_.ctx().type_display_name(result_type)));
        }

        const auto zero{
            a_.constant(a_.comp_.constants().intern(ip::zero_value{}, result_type), result_type)};
        return gir::value{a_.builder_.emit_binary(instruction_kind::SUB, zero, v, result_type),
                          result_type};
    }

    const bool checked{t == tag::neg && a_.runtime_safety() && types::is_integer(lane.get_kind()) &&
                       !gir::checks::checks_of(gir::semantics::int_unary_op::NEG, true).empty()};
    return gir::value{a_.builder_.emit_unary(instruction_kind::NEG, v, result_type, checked),
                      result_type};
}

auto vectors::vector_lane(const operand& vector, ref index_ref, const source& src)
    -> result<operand> {
    const auto  read{TRY(a_.read_through_reference(vector, src))};
    const auto& vec_type{a_.type_of(read)};
    const auto& vec{*types::vector_of(vec_type)};
    const auto  index{TRY(a_.resolve_value(index_ref, src))};
    auto&       usize_type{a_.builtin(types::type_kind::USIZE)};
    const auto  at{TRY(a_.coerce_to(index, usize_type, src, {.what = use_site::kind::STORE}))};

    // A known index past the lanes is an error wherever it is read
    const auto known_at{a_.comptime_value(at)};
    const auto i{known_at ? int_of(a_.comp_.constants(), *known_at) : stdx::none};
    const auto small{i ? i->to_u128() : stdx::none};
    const auto len{vec.len.known()};
    if (i && len && (!small || *small >= *len)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::SLICE_OUT_OF_BOUNDS,
            fmt::format("Index {} is out of bounds for a length of {}", i->to_string(), *len));
    }

    // A known lane of a known vector is that lane at compile time
    if (const auto lanes{lanes_of(read, vec.len)}; lanes && small && a_.is_comptime()) {
        return operand{(*lanes)[static_cast<usize>(*small)]};
    }

    TRY(a_.require_runtime(src));
    const auto vec_value{TRY(a_.as_runtime(read, src))};
    const auto idx{TRY(a_.as_runtime(at, src))};
    if (a_.runtime_safety() && !known_at) {
        auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
        const auto in_bounds{a_.builder_.emit_binary(
            gir::instruction_kind::LT, idx, a_.length_constant(vec.len), bool_type)};
        TRY(a_.guard(gir::value{in_bounds, bool_type}, gir::checks::INDEX_OUT_OF_BOUNDS, src));
    }

    // A known lane of a known vector is still read at runtime, but folds into what uses it
    auto&            lane{vec.underlying};
    const gir::value extracted{
        a_.builder_.emit_vector_op(gir::instruction_kind::EXTRACT_LANE, {vec_value, idx}, lane),
        lane};
    const auto lanes{lanes_of(read, vec.len)};
    if (lanes && small) { remember_built(extracted, (*lanes)[static_cast<usize>(*small)]); }

    return operand{extracted};
}

auto vectors::builtin_reduce(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(a_.expect_arity(args, 2, src));
    auto&      op_type{*TRY(a_.comp_.prelude_type("ReduceOp", a_.u_, src))};
    const auto op_given{TRY(a_.resolve_value(args[0], src))};
    const auto op{TRY(a_.coerce_to(op_given, op_type, src, {.what = use_site::kind::STORE}))};
    const auto op_index{a_.comptime_value(op)};
    const auto op_name{op_index ? a_.variant_name(*op_index) : stdx::none};
    if (!op_name) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "'@reduce' needs an operation known at compile time");
    }

    const auto  given{TRY(a_.resolve_value(args[1], src))};
    const auto  vector{TRY(a_.read_through_reference(given, src))};
    const auto& vec_type{a_.type_of(vector)};
    const auto  vec{types::vector_of(vec_type)};
    if (!vec) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'@reduce' needs a vector; found '{}'",
                                           a_.comp_.ctx().type_display_name(vec_type)));
    }

    auto&      lane{vec->underlying};
    const auto names{op_type.get_data().as<types::enum_t>().variant_names};
    const auto ordinal{static_cast<u8>(std::ranges::find(names, *op_name) - names.begin())};

    // A bitwise reduction takes integer or bool lanes, and the rest take numbers
    const bool bitwise_op{*op_name == "and" || *op_name == "or" || *op_name == "xor"};
    const bool fits{bitwise_op ? (is_int_like(lane) || lane.get_kind() == types::type_kind::BOOL)
                               : types::is_numeric(lane.get_kind())};
    if (!fits) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'@reduce': '.{}' does not reduce '{}' lanes",
                                           *op_name,
                                           a_.comp_.ctx().type_display_name(lane)));
    }

    // Known lanes fold left to right
    if (const auto lanes{lanes_of(vector, vec->len)}) {
        const auto  kind{[&] -> stdx::option<gir::instruction_kind> {
            if (*op_name == "add") { return gir::instruction_kind::ADD; }
            if (*op_name == "mul") { return gir::instruction_kind::MUL; }
            if (*op_name == "and") { return gir::instruction_kind::AND; }
            if (*op_name == "or") { return gir::instruction_kind::OR; }
            if (*op_name == "xor") { return gir::instruction_kind::XOR; }
            return stdx::none;
        }()};
        const auto& pool{a_.comp_.constants()};
        ip::index   folded{lanes->front()};
        for (usize i{1}; i < lanes->size(); ++i) {
            const auto next{(*lanes)[i]};
            if (kind) {
                // A reduction wraps, so a lane sum that overflows keeps its low bits
                const bool        bitwise{*kind == gir::instruction_kind::AND ||
                                          *kind == gir::instruction_kind::OR ||
                                          *kind == gir::instruction_kind::XOR};
                const binary_info info{.kind = *kind,
                                       .cls  = bitwise ? op_class::BITWISE : op_class::ARITHMETIC,
                                       .wrapping = types::is_integer(lane.get_kind())};
                const auto        value{
                    TRY(arith{a_}.fold_binary(info, lane, operand{folded}, operand{next}, src))};
                const auto known{value ? a_.comptime_value(*value) : stdx::none};
                ASSERT(known, "an operation on two known lanes folds");
                folded = *known;
                continue;
            }

            // `min` and `max` keep the lane that compares smaller or larger
            const binary_info less{.kind = gir::instruction_kind::LT, .cls = op_class::ORDERING};
            const auto        compared{
                TRY(arith{a_}.fold_binary(less, lane, operand{next}, operand{folded}, src))};
            const auto known{compared ? a_.comptime_value(*compared) : stdx::none};
            const auto is_less{known ? known_as<bool>(pool, *known) : stdx::none};
            ASSERT(is_less, "comparing two known lanes folds");
            if (*is_less == (*op_name == "min")) { folded = next; }
        }

        return operand{folded};
    }

    TRY(a_.require_runtime(src));
    const auto value{TRY(a_.as_runtime(vector, src))};
    return operand{gir::value{
        a_.builder_.emit_vector_op(gir::instruction_kind::REDUCE, {value}, lane, ordinal), lane}};
}

auto vectors::lane_error(syntax::builtin_t which, std::string message, const source& src)
    -> stdx::err<stop> {
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TYPE_MISMATCH,
                           fmt::format("'{}': {}", syntax::builtin_name(which), message));
}

auto vectors::builtin_shuffle(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(a_.expect_arity(args, 3, src));
    auto&      ctx{a_.comp_.ctx()};
    auto&      pool{a_.comp_.constants()};
    const auto display{[&](const operand& op) { return ctx.type_display_name(a_.type_of(op)); }};
    const auto fail{[&](usize arg, std::string message) {
        return lane_error(
            syntax::builtin_t::SHUFFLE, std::move(message), a_.arg_src(src, arg).value_or(src));
    }};

    const auto a_given{TRY(a_.resolve_value(args[0], src))};
    const auto a{TRY(a_.read_through_reference(a_given, src))};
    const auto a_vec{types::vector_of(a_.type_of(a))};
    if (!a_vec) { return fail(0, fmt::format("expects a vector; found '{}'", display(a))); }
    auto& lane{a_vec->underlying};

    // `undefined` stands for a vector of the first operand's shape
    const auto b_given{TRY(a_.resolve_value(args[1], src))};
    const bool b_undefined{a_.type_of(b_given).get_kind() == types::type_kind::UNDEFINED};
    const auto b{b_undefined ? operand{pool.intern(ip::undefined_value{}, a_.type_of(a))}
                             : TRY(a_.read_through_reference(b_given, src))};
    const auto b_vec{types::vector_of(a_.type_of(b))};
    if (!b_vec || !types::is_same_unqualified(b_vec->underlying, lane)) {
        return fail(1,
                    fmt::format("expects a vector of '{}' lanes; found '{}'",
                                ctx.type_display_name(lane),
                                display(b)));
    }

    // A `.{ 0, 1, -1 }` mask is that many `i32`s, each known at compile time
    auto       mask{TRY(a_.resolve_value(args[2], src))};
    auto&      i32_type{ctx.get_int(32, true)};
    const auto init{mask.as_opt<anon_init>()};
    if (init && a_.mod().tag_of(init->inst) == tag::init_array) {
        auto rec{a_.record(init->inst)};
        rec.skip_ref();
        auto& array{ctx.get_array(types::mut::CONSTANT, false, rec.refs_field().size(), i32_type)};
        mask = TRY(a_.coerce_to(mask, array, src, {.what = use_site::kind::STORE}));
    }

    const auto known_mask{a_.built_value(mask)};
    const auto agg{known_mask ? known_as<ip::aggregate_value>(pool, *known_mask) : stdx::none};
    if (!agg || agg->elements.empty()) {
        return fail(2, "the mask must be a compile-time array of lane indices");
    }

    if (agg->elements.size() > types::MAX_VECTOR_LEN) {
        return fail(2,
                    fmt::format("the mask selects {} lanes; a vector has at most {}",
                                agg->elements.size(),
                                types::MAX_VECTOR_LEN));
    }

    // An entry picks a lane of `a`, or with `~i` lane `i` of `b`, and `undefined` leaves it open
    std::vector<stdx::option<i64>> entries;
    const auto                     a_len{static_cast<i64>(TRY(analyzer::known_length(a_vec->len)))};
    const auto                     b_len{static_cast<i64>(TRY(analyzer::known_length(b_vec->len)))};
    for (usize i{0}; i < agg->elements.size(); ++i) {
        const auto element{agg->elements[i]};
        const auto exact{element ? int_of(pool, *element) : stdx::none};
        const auto small{exact ? exact->to_i128() : stdx::none};
        if (!small) {
            entries.emplace_back(stdx::none);
            continue;
        }

        const auto entry{static_cast<i64>(*small)};
        const bool from_a{entry >= 0};
        const auto picked{from_a ? entry : -entry - 1};
        if (picked >= (from_a ? a_len : b_len)) {
            return fail(2,
                        fmt::format("mask entry {} ({}) selects lane {} of '{}', which has {}",
                                    i,
                                    entry,
                                    picked,
                                    from_a ? display(a) : display(b),
                                    from_a ? a_len : b_len));
        }

        entries.emplace_back(entry);
    }

    auto& result_type{
        ctx.get_vector(types::mut::CONSTANT, static_cast<u32>(entries.size()), ctx.as_lane(lane))};

    // Known lanes are picked at compile time
    const auto known_a{lanes_of(a, a_vec->len)};
    const auto known_b{b_undefined ? stdx::none : lanes_of(b, b_vec->len)};
    if (known_a && (known_b || b_undefined)) {
        std::vector<stdx::option<ip::index>> picked;
        for (const auto entry : entries) {
            if (!entry) {
                picked.emplace_back(stdx::none);
            } else if (*entry >= 0) {
                picked.emplace_back((*known_a)[static_cast<usize>(*entry)]);
            } else if (known_b) {
                picked.emplace_back((*known_b)[static_cast<usize>(-*entry - 1)]);
            } else {
                picked.emplace_back(stdx::none);
            }
        }

        return operand{pool.intern(ip::aggregate_value{std::move(picked)}, result_type)};
    }

    // LLVM numbers `b`'s lanes after the longer operand's, which the shorter one is padded to
    TRY(a_.require_runtime(src));
    auto&                   i64_type{ctx.get_int(64, true)};
    const auto              offset{std::max(a_len, b_len)};
    std::vector<gir::value> operands{TRY(a_.as_runtime(a, src)), TRY(a_.as_runtime(b, src))};
    for (const auto entry : entries) {
        if (!entry) {
            operands.emplace_back(
                a_.constant(pool.intern(ip::undefined_value{}, i64_type), i64_type));
            continue;
        }

        const auto at{*entry >= 0 ? *entry : offset - *entry - 1};
        operands.emplace_back(a_.constant(pool.intern(at, i64_type), i64_type));
    }

    return operand{gir::value{a_.builder_.emit_vector_op(
                                  gir::instruction_kind::SHUFFLE, std::move(operands), result_type),
                              result_type}};
}

auto vectors::masked_load_comptime(gsl::span<const operand> given,
                                   types::type&             lane,
                                   const source&            src) -> result<operand> {
    auto&      pool{a_.comp_.constants()};
    auto&      ctx{a_.comp_.ctx()};
    const auto mask_vec{types::vector_of(a_.type_of(given[1]))};
    const auto mask{a_.comptime_value(given[1])};
    const auto view{TRY(a_.pointed_view(given[0], src))};
    const auto known_ptr{a_.comptime_value(given[0])};
    const auto address{!view && known_ptr && !pool.is_type(*known_ptr)
                           ? known_as<ip::address_value>(pool, *known_ptr)
                           : stdx::none};
    const auto elements{address ? addresses{a_}.address_elements(*address, lane)
                                : std::vector<ip::index>{}};
    if (!mask_vec || !mask || (!view && elements.empty())) {
        return a_.comp_.needs_runtime(a_.u_, src);
    }

    auto&      result_type{ctx.get_vector(types::mut::CONSTANT, mask_vec->len, ctx.as_lane(lane))};
    const auto kept{a_.type_of(given[2]).get_kind() == types::type_kind::UNDEFINED
                        ? stdx::option<ip::index>{}
                        : a_.comptime_value(TRY(a_.coerce_to(
                              given[2], result_type, src, {.what = use_site::kind::STORE})))};
    const auto bits{known_as<ip::aggregate_value>(pool, *mask)};
    const auto kept_lanes{kept ? known_as<ip::aggregate_value>(pool, *kept) : stdx::none};
    std::vector<stdx::option<ip::index>> lanes;
    for (usize i{0}, count{TRY(analyzer::known_length(mask_vec->len))}; i < count; ++i) {
        const auto bit{bits && i < bits->elements.size() && bits->elements[i]
                           ? known_as<bool>(pool, *bits->elements[i])
                           : stdx::none};
        if (bit && *bit) {
            if (i >= (view ? view->len : elements.size())) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::COMPTIME_EVALUATION_FAILED,
                                       "'@maskedLoad' reads a lane past the end of its memory");
            }
            if (view) {
                lanes.emplace_back(
                    a_.comptime_value(a_.load_comptime(heap_bytes{a_}.view_element(*view, i))));
                continue;
            }

            // A known address's values are read as the lane type
            const ip::address_value from{.symbol = {}, .pointee = {elements[i]}};
            const auto              lane_value{TRY(addresses{a_}.read_address(from, lane, src))};
            if (!lane_value) { return a_.comp_.needs_runtime(a_.u_, src); }
            lanes.emplace_back(*lane_value);
            continue;
        }

        lanes.emplace_back(kept_lanes && i < kept_lanes->elements.size()
                               ? kept_lanes->elements[i]
                               : stdx::option<ip::index>{pool.intern(ip::undefined_value{}, lane)});
    }
    return operand{pool.intern(ip::aggregate_value{std::move(lanes)}, result_type)};
}

auto vectors::builtin_masked(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    using syntax::builtin_t;
    TRY(a_.expect_arity(args, 3, src));
    auto&      ctx{a_.comp_.ctx()};
    auto&      pool{a_.comp_.constants()};
    const auto fail{[&](usize arg, std::string message) {
        return lane_error(which, std::move(message), a_.arg_src(src, arg).value_or(src));
    }};
    const auto display{[&](const operand& op) { return ctx.type_display_name(a_.type_of(op)); }};
    std::vector<operand> given;
    for (const auto arg : args) {
        const auto value{TRY(a_.resolve_value(arg, src))};
        given.emplace_back(TRY(a_.read_through_reference(value, src)));
    }

    // A pointer or a vector of pointers, and the lane type they point to
    const bool  is_load{which == builtin_t::MASKED_LOAD || which == builtin_t::GATHER};
    const bool  many{which == builtin_t::GATHER || which == builtin_t::SCATTER};
    const usize ptr_i{which == builtin_t::SCATTER ? 1UZ : 0UZ};
    const auto& ptr_type{a_.type_of(given[ptr_i])};
    const auto  ptrs{many ? types::vector_of(ptr_type) : stdx::none};
    const auto& slot{ptrs ? ptrs->underlying : ptr_type};
    const auto  lane{slot.get_kind() == types::type_kind::POINTER ? types::pointee_of(slot)
                                                                  : stdx::none};
    if (!lane || (many && !ptrs)) {
        return fail(ptr_i,
                    fmt::format("expects {}; found '{}'",
                                many ? "a vector of pointers" : "a pointer",
                                display(given[ptr_i])));
    }

    if (!is_load && slot.is_constant()) {
        return fail(ptr_i,
                    fmt::format("can't store through '{}', which points to constant memory",
                                ctx.type_display_name(slot)));
    }

    // Memory holds a `bool` as a byte, which a one-bit `bool` lane doesn't match
    if (lane->get_kind() == types::type_kind::BOOL) {
        return fail(ptr_i,
                    "a 'bool' lane has no memory form; load 'u8' lanes and compare them instead");
    }

    // A load from compile-time memory reads each lane the mask keeps where it lives
    if (which == builtin_t::MASKED_LOAD && a_.is_comptime()) {
        return masked_load_comptime(given, *lane, src);
    }
    TRY(a_.require_runtime(src));

    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto mask_of{[&](usize i, const types::element_count& len) -> result<gir::value> {
        auto&      shape{ctx.get_vector(types::mut::CONSTANT, len, bool_type)};
        const auto vec{types::vector_of(a_.type_of(given[i]))};
        if (!given[i].is<anon_init>() &&
            (!vec || vec->len != len || vec->underlying.get_kind() != types::type_kind::BOOL)) {
            return fail(i,
                        fmt::format("the mask must be a '@Vector({}, bool)'; found '{}'",
                                    len.to_string(),
                                    display(given[i])));
        }

        return a_.as_runtime(
            TRY(a_.coerce_to(given[i], shape, src, {.what = use_site::kind::STORE})), src);
    }};
    const auto name{syntax::builtin_name(which)};

    if (is_load) {
        const auto mask_vec{types::vector_of(a_.type_of(given[1]))};
        if (!ptrs && !mask_vec) {
            return fail(1,
                        fmt::format("the mask must be a '@Vector(N, bool)'; found '{}'",
                                    display(given[1])));
        }

        const auto len{ptrs ? ptrs->len : mask_vec->len};
        auto&      result_type{ctx.get_vector(types::mut::CONSTANT, len, ctx.as_lane(*lane))};
        const auto mask{TRY(mask_of(1, len))};

        // The lanes kept where the mask is false, `undefined` keeping none
        const auto passthru{[&] -> result<gir::value> {
            if (a_.type_of(given[2]).get_kind() == types::type_kind::UNDEFINED) {
                return a_.constant(pool.intern(ip::undefined_value{}, result_type), result_type);
            }

            const auto vec{vector_read(a_.type_of(given[2]))};
            if (!given[2].is<anon_init>() && (!vec || !types::is_assignable(*vec, result_type))) {
                return fail(2,
                            fmt::format("the lanes kept where the mask is false must be a '{}'; "
                                        "found '{}'",
                                        ctx.type_display_name(result_type),
                                        display(given[2])));
            }

            return a_.as_runtime(
                TRY(a_.coerce_to(given[2], result_type, src, {.what = use_site::kind::STORE})),
                src);
        }};
        const auto ptr{TRY(a_.as_runtime(given[0], src))};
        const auto kept{TRY(passthru())};
        const auto loaded{a_.builder_.emit_builtin_call(name, {ptr, mask, kept}, result_type)};
        return operand{gir::value{*loaded, result_type}};
    }

    // A store writes a vector of the pointed-to lanes
    const usize value_i{which == builtin_t::SCATTER ? 0UZ : 1UZ};
    const auto  value_vec{types::vector_of(a_.type_of(given[value_i]))};
    if (!value_vec || !types::is_same_unqualified(value_vec->underlying, *lane) ||
        (ptrs && ptrs->len != value_vec->len)) {
        return fail(
            value_i,
            fmt::format("expects a vector of '{}' lanes{}; found '{}'",
                        ctx.type_display_name(*lane),
                        ptrs ? fmt::format(" ({} of them)", ptrs->len.to_string()) : std::string{},
                        display(given[value_i])));
    }

    const auto first{TRY(a_.as_runtime(given[0], src))};
    const auto second{TRY(a_.as_runtime(given[1], src))};
    const auto mask{TRY(mask_of(2, value_vec->len))};
    DISCARD(a_.builder_.emit_builtin_call(
        name, {first, second, mask}, a_.builtin(types::type_kind::VOID_)));
    return a_.void_value();
}

auto vectors::builtin_vector_lookup(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 2, src));
    auto&      ctx{a_.comp_.ctx()};
    const auto fail{[&](usize arg, std::string message) {
        return lane_error(syntax::builtin_t::VECTOR_LOOKUP,
                          std::move(message),
                          a_.arg_src(src, arg).value_or(src));
    }};

    // Both are `@Vector(N, u8)` of one `N`, which the targets' byte-table instructions cover
    std::array<operand, 2> given;
    for (usize i{0}; i < given.size(); ++i) {
        given[i] = TRY(a_.read_through_reference(TRY(a_.resolve_value(args[i], src)), src));
    }
    const auto byte_vector{[&](usize i) -> result<usize> {
        const auto& type{a_.type_of(given[i])};
        const auto  vec{types::vector_of(type)};
        if (!vec || !types::is_unsigned_integer(vec->underlying) ||
            types::int_width(vec->underlying) != 8) {
            return fail(
                i,
                fmt::format("expects a '@Vector(N, u8)'; found '{}'", ctx.type_display_name(type)));
        }
        const auto lanes{TRY(analyzer::known_length(vec->len))};
        if (!std::ranges::contains(std::array{8UZ, 16UZ, 32UZ, 64UZ}, lanes)) {
            return fail(i, fmt::format("expects 8, 16, 32 or 64 lanes; found {}", lanes));
        }
        return lanes;
    }};
    const auto len{TRY(byte_vector(0))};
    if (TRY(byte_vector(1)) != len) {
        return fail(1,
                    fmt::format("expects as many lanes as the table, {}; found '{}'",
                                len,
                                ctx.type_display_name(a_.type_of(given[1]))));
    }
    auto& lane{types::vector_of(a_.type_of(given[0]))->underlying};
    auto& result_type{ctx.get_vector(types::mut::CONSTANT, len, lane)};

    // Known lanes are looked up one at a time
    const auto known_table{lanes_of(given[0], len)};
    const auto known_indices{lanes_of(given[1], len)};
    if (known_table && known_indices) {
        auto&                                pool{a_.comp_.constants()};
        std::vector<stdx::option<ip::index>> elements;
        for (const auto index : *known_indices) {
            const auto at{
                int_of(pool, index).and_then([](const big_int& v) { return v.to_u128(); })};
            elements.emplace_back(at && *at < len ? (*known_table)[static_cast<usize>(*at)]
                                                  : intern_int(pool, big_int{u128{0}}, lane));
        }
        return operand{pool.intern(ip::aggregate_value{std::move(elements)}, result_type)};
    }

    TRY(a_.require_runtime(src));
    const auto table{TRY(a_.as_runtime(given[0], src))};
    const auto indices{TRY(a_.as_runtime(given[1], src))};
    return operand{gir::value{
        a_.builder_.emit_vector_op(gir::instruction_kind::LOOKUP, {table, indices}, result_type),
        result_type}};
}

auto vectors::builtin_select(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(a_.expect_arity(args, 3, src));
    const auto pred_given{TRY(a_.resolve_value(args[0], src))};
    const auto pred{TRY(a_.read_through_reference(pred_given, src))};
    const auto pred_vec{types::vector_of(a_.type_of(pred))};
    if (!pred_vec || pred_vec->underlying.get_kind() != types::type_kind::BOOL) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "'@select' needs a vector of bool as its predicate");
    }

    // The lane type is the first vector branch's, a scalar branch taking every lane
    const auto a{TRY(a_.resolve_value(args[1], src))};
    const auto b{TRY(a_.resolve_value(args[2], src))};
    const auto len{pred_vec->len};
    for (const auto& branch : {a, b}) {
        const auto shape{vector_read(a_.type_of(branch))};
        const auto vec{shape ? types::vector_of(*shape) : stdx::none};
        if (vec && vec->len != len) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   fmt::format("'@select': the mask must be a '@Vector({}, bool)'; "
                                               "found '{}'",
                                               vec->len.to_string(),
                                               a_.comp_.ctx().type_display_name(a_.type_of(pred))));
        }
    }
    auto&      lane{[&] -> types::type& {
        if (const auto va{vector_read(a_.type_of(a))}) { return types::vector_of(*va)->underlying; }
        if (const auto vb{vector_read(a_.type_of(b))}) { return types::vector_of(*vb)->underlying; }
        return a_.comp_.ctx().default_concrete(a_.type_of(a));
    }()};
    const auto av{TRY(vector_operand(a, lane, len, src))};
    const auto bv{TRY(vector_operand(b, lane, len, src))};
    auto&      result_type{a_.comp_.ctx().get_vector(types::mut::CONSTANT, len, lane)};

    // Known lanes are picked one at a time
    const auto known_pred{lanes_of(pred, len)};
    const auto known_a{lanes_of(av, len)};
    const auto known_b{lanes_of(bv, len)};
    if (known_pred && known_a && known_b) {
        auto&                                pool{a_.comp_.constants()};
        std::vector<stdx::option<ip::index>> elements;
        for (usize i{0}; i < known_pred->size(); ++i) {
            const auto picked{pool.value_at((*known_pred)[i]).data.as_opt<bool>()};
            elements.emplace_back(picked && *picked ? (*known_a)[i] : (*known_b)[i]);
        }

        return operand{pool.intern(ip::aggregate_value{std::move(elements)}, result_type)};
    }

    TRY(a_.require_runtime(src));
    const auto pv{TRY(a_.as_runtime(pred, src))};
    const auto lv{TRY(runtime_lanes(a, av, src))};
    const auto rv{TRY(runtime_lanes(b, bv, src))};
    return operand{gir::value{
        a_.builder_.emit_vector_op(gir::instruction_kind::SELECT, {pv, lv, rv}, result_type),
        result_type}};
}

} // namespace ghoti::sema::analysis
