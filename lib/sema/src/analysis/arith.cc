#include "arith.hh"

#include <algorithm>
#include <array>
#include <compare>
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

#include "addresses.hh"
#include "bounded_bodies.hh"
#include "comparison.hh"
#include "entry.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/semantics.hh"
#include "heap_bytes.hh"
#include "index.hh"
#include "module/sema/error.hh"
#include "operators.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "target/info.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "vectors.hh"

namespace ghoti::sema::analysis {

namespace semantics = gir::semantics;
using gir::instruction_kind;

namespace {

constexpr u64 MAX_COMPTIME_INT_BITS{u64{1} << 24};

[[nodiscard]] constexpr auto binary_info_of(tag t) noexcept -> binary_info {
    using enum op_class;
    switch (t) {
    case tag::add:      return {instruction_kind::ADD, ARITHMETIC};
    case tag::sub:      return {instruction_kind::SUB, ARITHMETIC};
    case tag::mul:      return {instruction_kind::MUL, ARITHMETIC};
    case tag::div:      return {instruction_kind::DIV, ARITHMETIC};
    case tag::mod:      return {instruction_kind::MOD, ARITHMETIC};
    case tag::add_wrap: return {instruction_kind::ADD, ARITHMETIC, true};
    case tag::sub_wrap: return {instruction_kind::SUB, ARITHMETIC, true};
    case tag::mul_wrap: return {instruction_kind::MUL, ARITHMETIC, true};
    case tag::add_sat:  return {instruction_kind::ADD, ARITHMETIC, false, true};
    case tag::sub_sat:  return {instruction_kind::SUB, ARITHMETIC, false, true};
    case tag::mul_sat:  return {instruction_kind::MUL, ARITHMETIC, false, true};
    case tag::shl:      return {instruction_kind::SHL, SHIFT};
    case tag::shl_wrap: return {instruction_kind::SHL, SHIFT, true};
    case tag::shl_sat:  return {instruction_kind::SHL, SHIFT, false, true};
    case tag::shr:      return {instruction_kind::SHR, SHIFT};
    case tag::bit_and:  return {instruction_kind::AND, BITWISE};
    case tag::bit_or:   return {instruction_kind::OR, BITWISE};
    case tag::bit_xor:  return {instruction_kind::XOR, BITWISE};
    case tag::cmp_eq:   return {instruction_kind::EQ, EQUALITY};
    case tag::cmp_ne:   return {instruction_kind::NE, EQUALITY};
    case tag::cmp_lt:   return {instruction_kind::LT, ORDERING};
    case tag::cmp_le:   return {instruction_kind::LE, ORDERING};
    case tag::cmp_gt:   return {instruction_kind::GT, ORDERING};
    case tag::cmp_ge:   return {instruction_kind::GE, ORDERING};
    default:            UNREACHABLE("not a binary operator");
    }
}

// An operator that computes in its operands' type, which an expected type can widen
[[nodiscard]] constexpr auto is_widenable_operator(tag t) noexcept -> bool {
    switch (t) {
    case tag::add:
    case tag::sub:
    case tag::mul:
    case tag::div:
    case tag::mod:
    case tag::add_wrap:
    case tag::sub_wrap:
    case tag::mul_wrap:
    case tag::add_sat:
    case tag::sub_sat:
    case tag::mul_sat:
    case tag::bit_and:
    case tag::bit_or:
    case tag::bit_xor:  return true;
    default:            return false;
    }
}

[[nodiscard]] auto compare_op_of(instruction_kind kind) noexcept -> semantics::int_compare_op {
    switch (kind) {
    case instruction_kind::EQ: return semantics::int_compare_op::EQ;
    case instruction_kind::NE: return semantics::int_compare_op::NE;
    case instruction_kind::LT: return semantics::int_compare_op::LT;
    case instruction_kind::LE: return semantics::int_compare_op::LE;
    case instruction_kind::GT: return semantics::int_compare_op::GT;
    default:                   return semantics::int_compare_op::GE;
    }
}

// Whether the operator applies to operands of these types, before looking for their peer
[[nodiscard]] auto applies(op_class cls, const types::type& lhs, const types::type& rhs) noexcept
    -> bool {
    const auto numeric{types::is_numeric(lhs.get_kind()) && types::is_numeric(rhs.get_kind())};
    const bool same_enum{lhs.get_kind() == types::type_kind::ENUM &&
                         types::is_same_unqualified(lhs, rhs)};
    switch (cls) {
    case op_class::ARITHMETIC: return numeric;
    // An enum orders by its values and `false` comes before `true`, as their interfaces say
    case op_class::ORDERING:   return numeric || (is_bool(lhs) && is_bool(rhs)) || same_enum;
    case op_class::BITWISE:
    case op_class::SHIFT:      return is_int_like(lhs) && is_int_like(rhs);
    case op_class::EQUALITY:   return numeric || (is_bool(lhs) && is_bool(rhs)) || same_enum;
    }

    return false;
}

[[nodiscard]] auto compare(semantics::int_compare_op op, const big_int& lhs, const big_int& rhs)
    -> bool {
    switch (op) {
    case semantics::int_compare_op::EQ: return lhs == rhs;
    case semantics::int_compare_op::NE: return lhs != rhs;
    case semantics::int_compare_op::LT: return lhs < rhs;
    case semantics::int_compare_op::LE: return lhs <= rhs;
    case semantics::int_compare_op::GT: return lhs > rhs;
    case semantics::int_compare_op::GE: return lhs >= rhs;
    }

    return false;
}

} // namespace

auto arith::folds_exactly(const types::type& t) -> bool {
    return t.get_kind() != types::type_kind::INT || types::int_width(t) <= 128;
}

auto analyzer::domain_of(const types::type& t) const -> semantics::int_domain {
    const auto bits{t.get_kind() == types::type_kind::INT ? types::int_width(t)
                                                          : static_cast<u16>(comp_.ptr_bits())};
    return {.bits = bits, .is_signed = types::is_signed_integer(t)};
}

auto arith::checks_overflow(semantics::int_op op, const types::type& t) const -> bool {
    return a_.runtime_safety() && types::is_integer(t.get_kind()) &&
           !gir::checks::checks_of(op, types::is_signed_integer(t)).empty();
}

auto arith::reading_binary(gsl::span<const inst_id> body, inst_id call) const
    -> stdx::option<inst_id> {
    const auto from{std::ranges::find(body, call)};
    for (auto at{from}; at != body.end(); ++at) {
        switch (a_.mod().tag_of(*at)) {
        case tag::add:
        case tag::sub:
        case tag::mul:
        case tag::div:
        case tag::mod:
        case tag::add_wrap:
        case tag::sub_wrap:
        case tag::mul_wrap:
        case tag::add_sat:
        case tag::sub_sat:
        case tag::mul_sat:
        case tag::bit_and:
        case tag::bit_or:
        case tag::bit_xor:
        case tag::cmp_eq:
        case tag::cmp_ne:
        case tag::cmp_lt:
        case tag::cmp_le:
        case tag::cmp_gt:
        case tag::cmp_ge:
            if (a_.mod().data_of(*at).bin.lhs == inst_ref(call)) { return *at; }
            break;
        default: break;
        }
    }

    return stdx::none;
}

auto arith::counter_range(ref r, const operand& op) const -> stdx::option<value_range> {
    if (const auto slot{op.as_opt<slot_value>()}) { return slot->range; }
    const auto inst{as_inst(r)};
    if (!inst || !a_.is_comptime() || !a_.comptime_value(op)) { return stdx::none; }
    const auto found{a_.counter_ranges_.find(*inst)};
    if (found == a_.counter_ranges_.end()) { return stdx::none; }
    return found->second;
}

auto arith::ranged_arithmetic(inst_id            inst,
                              const binary_info& info,
                              const operand&     lhs,
                              const operand&     rhs,
                              const source&      src) -> result<stdx::option<operand>> {
    // Another turn of an outer loop may have given this result a range
    a_.counter_ranges_.erase(inst);
    const auto kind{info.kind};
    if (info.wrapping || info.saturating ||
        (kind != instruction_kind::ADD && kind != instruction_kind::SUB &&
         kind != instruction_kind::MUL)) {
        return stdx::none;
    }

    // Exactly one side is a range capture, and the other an untyped constant
    const auto& d{a_.mod().data_of(inst)};
    const auto  lhs_range{counter_range(d.bin.lhs, lhs)};
    const auto  rhs_range{counter_range(d.bin.rhs, rhs)};
    if (lhs_range.has_value() == rhs_range.has_value()) { return stdx::none; }
    const auto& capture{lhs_range ? lhs : rhs};
    const auto& other{lhs_range ? rhs : lhs};
    if (a_.type_of(other).get_kind() != types::type_kind::COMPTIME_INT) { return stdx::none; }
    const auto known{a_.comptime_value(other)};
    const auto constant_value{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
    if (!constant_value) { return stdx::none; }

    const auto& c{*constant_value};
    const auto& range{lhs_range ? *lhs_range : *rhs_range};
    value_range out{range};
    if (kind == instruction_kind::ADD) {
        out = {.lo = range.lo + c, .hi = range.hi + c};
    } else if (kind == instruction_kind::SUB) {
        out = lhs_range ? value_range{.lo = range.lo - c, .hi = range.hi - c}
                        : value_range{.lo = c - range.hi, .hi = c - range.lo};
    } else {
        const auto a{range.lo * c};
        const auto b{range.hi * c};
        out = a < b ? value_range{.lo = a, .hi = b} : value_range{.lo = b, .hi = a};
    }

    // Computed in the counter's type
    const auto holds{[&](const value_range& r, const types::type& t) {
        return types::comptime_int_fits(r.lo, t, a_.comp_.ptr_bits()) &&
               types::comptime_int_fits(r.hi, t, a_.comp_.ptr_bits());
    }};
    auto&      counter{a_.type_of(capture)};
    auto&      signed_size{a_.builtin(types::type_kind::ISIZE)};
    auto*      work{&counter};
    if (!holds(out, counter)) {
        if (!holds(out, signed_size) || !holds(range, signed_size)) { return stdx::none; }
        work = &signed_size;
    }

    const auto slot{capture.as_opt<slot_value>()};
    if (!slot) {
        auto&      pool{a_.comp_.constants()};
        const auto now{int_of(pool, *a_.comptime_value(capture))};
        if (!now) { return stdx::none; }
        const auto result{kind == instruction_kind::ADD   ? *now + c
                          : kind == instruction_kind::MUL ? *now * c
                          : lhs_range                     ? *now - c
                                                          : c - *now};
        a_.counter_ranges_.insert_or_assign(inst, std::move(out));
        return operand{intern_int(pool, result, *work)};
    }

    TRY(a_.require_runtime(src));
    auto value{
        a_.load(place{.address = slot->address, .pointee = slot->type, .is_mutable = false})};
    if (work != &counter) {
        value = gir::value{a_.builder_.emit_cast(instruction_kind::INT_CAST, value, *work), *work};
    }
    const auto by{a_.constant(intern_int(a_.comp_.constants(), c, *work), *work)};
    const auto result{
        a_.builder_.emit_binary(kind, lhs_range ? value : by, lhs_range ? by : value, *work)};
    const auto spilled{a_.builder_.emit_alloca(*work)};
    a_.builder_.emit_store(spilled, gir::value{result, *work}).is_initializer = true;
    return operand{slot_value{.address    = gir::value{spilled, *work},
                              .type       = work,
                              .is_mutable = false,
                              .range      = std::move(out)}};
}

auto arith::read_reference(const operand& op, const source& src) -> result<operand> {
    if (a_.type_of(op).get_kind() != types::type_kind::REFERENCE) { return op; }
    if (const auto referent{TRY(a_.comptime_referent(op, src))}) { return operand{*referent}; }
    if (a_.is_comptime()) { return op; }
    return a_.read_through_reference(TRY(a_.as_runtime(op, src)), src);
}

auto arith::analyze_binary(inst_id inst, tag t) -> result<operand> {
    const auto& d{a_.mod().data_of(inst)};
    const auto& src{a_.src_of(inst)};
    // Another turn of an `unroll` may give the operator other types
    a_.operator_calls_.erase(inst);
    a_.assigned_in_place_.erase(inst);
    auto lhs{TRY(a_.resolve_value(d.bin.lhs, src))};

    // A compound assignment stores through the reference its left side was read through. A
    // union's tag is compared through the reference
    const auto reads_through{[&](const operand& op) {
        const auto& type{a_.type_of(op)};
        return type.get_kind() == types::type_kind::REFERENCE && !a_.is_comptime() &&
               !types::pointee_of(type)->get_data().is<types::union_t>();
    }};
    const auto early{a_.early_reads_.find(inst)};
    const bool read_early{early != a_.early_reads_.end()};
    if (read_early) {
        a_.reference_reads_.insert_or_assign(inst, early->second.first);
        lhs = early->second.second;
        a_.early_reads_.erase(early);
    } else if (reads_through(lhs)) {
        const auto address{TRY(a_.as_runtime(lhs, src))};
        a_.reference_reads_.insert_or_assign(inst, address);
        lhs = TRY(a_.read_through_reference(address, src));
    }

    auto rhs{TRY(a_.resolve_value(d.bin.rhs, src))};
    if (a_.reference_reads_.contains(inst) && !read_early) {
        const auto made{as_inst(d.bin.lhs).and_then([&](inst_id i) {
            const auto found{a_.reference_segments_.find(i)};
            return found == a_.reference_segments_.end()
                       ? stdx::option<gir::segment_id>{}
                       : stdx::option<gir::segment_id>{found->second};
        })};
        ASSERT(!made || *made == a_.builder_.get_segment()->get_id(),
               "AstGen reads a reference early when the right side branches");
    }
    if (reads_through(rhs)) { rhs = TRY(a_.read_through_reference(rhs, src)); }

    // A compile-time reference is read for what it refers to
    for (auto* side : {&lhs, &rhs}) {
        if (a_.type_of(*side).get_kind() != types::type_kind::REFERENCE ||
            (!TRY(a_.memory_place(*side, src)) && !a_.is_comptime())) {
            continue;
        }

        if (const auto referent{TRY(a_.comptime_referent(*side, src))}) {
            *side = operand{*referent};
        }
    }

    // A type a program declares means what its impls of `std.ops` say
    if (const auto called{TRY(operators{a_}.binary(inst, t, lhs, rhs, src))}) { return *called; }

    // An enum literal names a variant of the other side's enum
    if (lhs.is<enum_literal>() && a_.type_of(rhs).get_kind() == types::type_kind::ENUM) {
        lhs = TRY(a_.coerce_to(lhs, a_.type_of(rhs), src, {.what = use_site::kind::STORE}));
    } else if (rhs.is<enum_literal>() && a_.type_of(lhs).get_kind() == types::type_kind::ENUM) {
        rhs = TRY(a_.coerce_to(rhs, a_.type_of(lhs), src, {.what = use_site::kind::STORE}));
    }

    // Branches yielding untyped literals take the other side's type
    for (auto [side, other] : {std::pair{&lhs, &rhs}, std::pair{&rhs, &lhs}}) {
        if (!side->is<merge_ref>() || !a_.awaits_type(*side) || a_.awaits_type(*other) ||
            other->is<merge_ref>()) {
            continue;
        }

        auto&      other_type{a_.type_of(*other)};
        const auto referent{other_type.get_kind() == types::type_kind::REFERENCE
                                ? types::pointee_of(other_type)
                                : stdx::none};
        auto&      target{referent ? *referent : other_type};
        if (types::is_comptime_numeric(target.get_kind()) || !a_.untyped_takes(*side, target)) {
            continue;
        }

        *side = TRY(a_.coerce_to(*side, target, src, {.what = use_site::kind::STORE}));
        break;
    }

    // A type only takes part in an operator alongside another type
    {
        auto&      pool{a_.comp_.constants()};
        const auto is_type{[&](const operand& op) {
            const auto known{a_.comptime_value(op)};
            return known && pool.is_type(*known);
        }};
        const bool lhs_type{is_type(lhs)};
        if (lhs_type != is_type(rhs)) {
            const auto& named{pool.type_at(*a_.comptime_value(lhs_type ? lhs : rhs))};
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_USED_AS_VALUE,
                                   fmt::format("'{}' is a type, not a value",
                                               a_.comp_.ctx().type_display_name(named)));
        }
    }

    const auto info{binary_info_of(t)};
    if (const auto known{compare_out_of_range(info, lhs, rhs)}) {
        return operand{a_.comp_.constants().intern(*known, a_.builtin(types::type_kind::BOOL))};
    }

    if (info.cls == op_class::EQUALITY) {
        // Types are interned, so two are equal when they are the same type
        const auto lhs_known{a_.comptime_value(lhs)};
        const auto rhs_known{a_.comptime_value(rhs)};
        auto&      pool{a_.comp_.constants()};
        if (lhs_known && rhs_known && pool.is_type(*lhs_known) && pool.is_type(*rhs_known)) {
            const bool same{&pool.type_at(*lhs_known) == &pool.type_at(*rhs_known)};
            return operand{
                pool.intern(t == tag::cmp_eq ? same : !same, a_.builtin(types::type_kind::BOOL))};
        }

        // A `.name` that isn't one of the type's fields names a declaration
        for (auto [side, other] : {std::pair{&lhs, &rhs}, std::pair{&rhs, &lhs}}) {
            const auto literal{side->as_opt<enum_literal>()};
            if (!literal) { continue; }
            auto&      type{a_.type_of(*other)};
            const auto st{type.get_data().as_opt<types::struct_t>()};
            const auto un{type.get_data().as_opt<types::union_t>()};
            if (!st && !un) { continue; }
            const auto names{st ? st->field_names : un->field_names};
            if (!std::ranges::contains(names, a_.literal_name(*literal))) {
                *side = TRY(a_.coerce_to(*side, type, src, {.what = use_site::kind::STORE}));
            }
        }
        if (const auto compared{TRY(compare_tag(info, lhs, rhs, src))}) { return *compared; }
        if (const auto compared{TRY(compare_pointers(info, lhs, rhs, src))}) { return *compared; }
    }

    // A range capture takes the other side's integer type when that holds every value it takes
    const auto narrows_to{[&](ref at, const operand& capture, const operand& other) {
        const auto  range{counter_range(at, capture)};
        const auto& target{a_.type_of(other)};
        return range && types::is_integer(target.get_kind()) &&
               !types::is_same_unqualified(a_.type_of(capture), target) &&
               types::comptime_int_fits(range->lo, target, a_.comp_.ptr_bits()) &&
               types::comptime_int_fits(range->hi, target, a_.comp_.ptr_bits());
    }};
    // A one-argument cast takes the type of the side it meets
    const auto cast_meets{[&](const operand& cast, const operand& other) {
        return info.cls != op_class::SHIFT && cast.is<cast_ref>() && !other.is<cast_ref>() &&
               !a_.is_untyped_literal(other) &&
               !types::is_comptime_numeric(a_.type_of(other).get_kind());
    }};
    // An inferred cast as a shift amount takes the shifted value's type
    if (info.cls == op_class::SHIFT && rhs.is<cast_ref>() && !lhs.is<cast_ref>() &&
        !a_.is_untyped_literal(lhs) && !types::is_comptime_numeric(a_.type_of(lhs).get_kind())) {
        rhs = TRY(a_.coerce_to(rhs, a_.type_of(lhs), src, {.what = use_site::kind::STORE}));
    }

    // An untyped array literal takes a vector's type, or waits for the vector it is used as
    const auto array_literal{[&](const operand& op) {
        const auto init{op.as_opt<anon_init>()};
        return init && a_.mod().tag_of(init->inst) == tag::init_array;
    }};
    for (auto [side, other] : {std::pair{&lhs, &rhs}, std::pair{&rhs, &lhs}}) {
        if (!array_literal(*side) || array_literal(*other)) { continue; }
        if (vectors{a_}.vector_read(a_.type_of(*other))) {
            *side =
                TRY(a_.coerce_to(*side, a_.type_of(*other), src, {.what = use_site::kind::STORE}));
        } else if (types::is_numeric(a_.type_of(*other).get_kind()) || other->is<cast_ref>()) {
            return cast_ref{inst};
        }
    }

    // A shift has the type of what it shifts, which waits for the one the shift is used as
    if (info.cls == op_class::SHIFT && a_.waits_within(lhs)) { return cast_ref{inst}; }

    // A comparison says nothing of the type of a call that left it out, so its defaults do
    if (info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING) {
        const std::array sides{std::pair{&lhs, d.bin.lhs}, std::pair{&rhs, d.bin.rhs}};
        for (usize i{0}; i < sides.size(); ++i) {
            const auto& other{*sides[1 - i].first};
            const bool  typed{!other.is<cast_ref>() && !a_.is_untyped_literal(other) &&
                              !types::is_comptime_numeric(a_.type_of(other).get_kind())};
            if (typed || !a_.waits_within(*sides[i].first)) { continue; }
            *sides[i].first = TRY(a_.settled(*sides[i].first, src, as_inst(sides[i].second)));
            break;
        }
    }

    if (cast_meets(lhs, rhs)) {
        lhs = TRY(a_.coerce_to(lhs, a_.type_of(rhs), src, {.what = use_site::kind::STORE}));
    } else if (cast_meets(rhs, lhs)) {
        rhs = TRY(a_.coerce_to(rhs, a_.type_of(lhs), src, {.what = use_site::kind::STORE}));
    } else if (info.cls != op_class::SHIFT && (lhs.is<cast_ref>() || rhs.is<cast_ref>())) {
        // Arithmetic of an inferred cast and an untyped value waits for the type it is used as
        if (info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::TYPE_MISMATCH,
                                   "An inferred cast compared with an untyped value has no type to "
                                   "take; write the type");
        }

        return cast_ref{inst};
    }

    if (narrows_to(d.bin.lhs, lhs, rhs)) {
        lhs = TRY(a_.coerce_to(lhs, a_.type_of(rhs), src, {.what = use_site::kind::STORE}));
    } else if (narrows_to(d.bin.rhs, rhs, lhs)) {
        rhs = TRY(a_.coerce_to(rhs, a_.type_of(lhs), src, {.what = use_site::kind::STORE}));
    }

    // See issue #504 for motivation
    if (const auto ranged{TRY(ranged_arithmetic(inst, info, lhs, rhs, src))}) { return *ranged; }

    auto& lhs_type{a_.type_of(lhs)};
    auto& rhs_type{a_.type_of(rhs)};
    if (lhs_type.is_poison() || rhs_type.is_poison()) { return stdx::err{stop::POISON}; }

    // A vector side applies the operator lane by lane
    if (vectors{a_}.vector_read(lhs_type) || vectors{a_}.vector_read(rhs_type)) {
        return vectors{a_}.vector_binary(info, lhs, rhs, src);
    }

    // Two uncoerced `.name`s are equal when their names are
    const auto lhs_literal{lhs.as_opt<enum_literal>()};
    const auto rhs_literal{rhs.as_opt<enum_literal>()};
    if (info.cls == op_class::EQUALITY && lhs_literal && rhs_literal) {
        const bool same{a_.literal_name(*lhs_literal) == a_.literal_name(*rhs_literal)};
        return operand{a_.comp_.constants().intern(info.kind == instruction_kind::EQ ? same : !same,
                                                   a_.builtin(types::type_kind::BOOL))};
    }

    // `void` has a single value, so two of them are always equal
    if (info.cls == op_class::EQUALITY && lhs_type.get_kind() == types::type_kind::VOID_ &&
        rhs_type.get_kind() == types::type_kind::VOID_) {
        return operand{a_.comp_.constants().intern(info.kind == instruction_kind::EQ,
                                                   a_.builtin(types::type_kind::BOOL))};
    }

    // `ptr + n`, `n + ptr` and `ptr - n` step by whole pointees, the pointer written first
    const bool lhs_ptr{lhs_type.get_kind() == types::type_kind::POINTER};
    const bool rhs_ptr{rhs_type.get_kind() == types::type_kind::POINTER};
    const bool offsets{(info.kind == instruction_kind::ADD && lhs_ptr != rhs_ptr) ||
                       (info.kind == instruction_kind::SUB && lhs_ptr && !rhs_ptr)};
    if (offsets && !info.wrapping && !info.saturating) {
        const auto& ptr{lhs_ptr ? lhs : rhs};
        const auto& count{lhs_ptr ? rhs : lhs};
        // A step is one pointee, which an opaque pointee has no size for
        const auto& stepped{a_.type_of(ptr)};
        if (const auto pointee{types::pointee_of(stepped)};
            pointee && pointee->get_kind() == types::type_kind::OPAQUE) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::OPERATOR_TYPE_MISMATCH,
                fmt::format("Pointer arithmetic requires a pointee of known size; "
                            "'{}' has none",
                            a_.comp_.ctx().type_display_name(stepped)));
        }

        if (is_int_like(a_.type_of(count))) {
            // A pointer into compile-time memory moves there, by a known count
            const auto known{a_.comptime_value(ptr)};
            const auto steps{a_.comptime_value(count).and_then(
                [&](ip::index n) { return int_of(a_.comp_.constants(), n); })};
            if (known && steps && !a_.comp_.constants().is_type(*known)) {
                const auto signed_by{info.kind == instruction_kind::SUB ? -*steps : *steps};
                if (const auto moved{TRY(heap_bytes{a_}.step_memory(*known, signed_by, src))}) {
                    return operand{*moved};
                }
                if (const auto moved{TRY(addresses{a_}.step_address(*known, signed_by, src))}) {
                    return operand{*moved};
                }
            }

            TRY(a_.require_runtime(src));
            const auto at{TRY(a_.as_runtime(ptr, src))};
            const auto typed{types::is_comptime_numeric(a_.type_of(count).get_kind())
                                 ? TRY(a_.coerce_to(count,
                                                    a_.builtin(types::type_kind::USIZE),
                                                    src,
                                                    {.what = use_site::kind::STORE}))
                                 : count};
            auto&      stepped_type{*TRY(stepped_pointer(*at.type, typed, src))};
            const auto by{TRY(a_.as_runtime(typed, src))};
            return gir::value{a_.builder_.emit_binary(info.kind, at, by, stepped_type),
                              stepped_type};
        }
    }

    // Wrapping and saturating arithmetic only exists for integers
    if ((info.wrapping || info.saturating) && (!is_int_like(lhs_type) || !is_int_like(rhs_type))) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("operator '{}' expects two integer operands; found '{}' "
                                           "and '{}'",
                                           operator_spelling(t),
                                           a_.comp_.ctx().type_display_name(lhs_type),
                                           a_.comp_.ctx().type_display_name(rhs_type)));
    }

    // Two known strings concatenate with `+` and compare by their bytes
    if (const auto folded{string_binary(info, lhs, rhs)}) { return operand{*folded}; }
    if (const auto standing{TRY(bounded_bodies{a_}.stand_in_binary(inst, t, lhs, rhs, src))}) {
        return *standing;
    }

    // Other types compare through `builtin`'s comparison interfaces, elements included
    if (info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING) {
        if (const auto compared{TRY(comparisons{a_}.compare_through_interfaces(
                t, lhs, rhs, d.bin.lhs, d.bin.rhs, src))}) {
            return *compared;
        }
    }

    // What's left applies only to numbers, bools and enums
    const auto plain{[](const types::type& type) {
        return types::is_numeric(type.get_kind()) || type.get_kind() == types::type_kind::BOOL ||
               type.get_kind() == types::type_kind::ENUM;
    }};
    if (!plain(lhs_type) || !plain(rhs_type) || !applies(info.cls, lhs_type, rhs_type)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            messages::operator_mismatch(a_.comp_.ctx(), operator_spelling(t), lhs_type, rhs_type));
    }

    if (info.cls == op_class::SHIFT) { return analyze_shift(inst, info, lhs, rhs); }

    if (const auto merged{TRY(fold_into_merge(info, lhs, rhs, src))}) { return *merged; }

    const std::array operands{lhs, rhs};
    auto&            peer{*TRY(a_.peer_type(operands, src))};

    // Untyped operands only stay untyped when both are known
    const bool both_known{a_.comptime_value(lhs) && a_.comptime_value(rhs)};
    auto&      work{both_known || !types::is_comptime_numeric(peer.get_kind())
                        ? peer
                        : a_.comp_.ctx().default_concrete(peer)};
    const auto l{
        TRY(a_.coerce_to(lhs, work, src, {.what = use_site::kind::STORE, .from = d.bin.lhs}))};
    const auto r{
        TRY(a_.coerce_to(rhs, work, src, {.what = use_site::kind::STORE, .from = d.bin.rhs}))};

    if (const auto folded{TRY(fold_binary(info, work, l, r, src))}) { return *folded; }
    TRY(a_.require_runtime(src));
    const bool is_comparison{info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING};
    const auto lv{TRY(a_.as_runtime(l, src))};
    const auto rv{TRY(a_.as_runtime(r, src))};
    if (is_comparison) {
        auto& result_type{a_.builtin(types::type_kind::BOOL)};
        return gir::value{a_.builder_.emit_binary(info.kind, lv, rv, result_type), result_type};
    }

    auto&      result_type{a_.type_of(operand{lv})};
    const auto op{semantics::int_op_of(info.kind, info.wrapping, info.saturating)};
    const bool checked{op && checks_overflow(*op, result_type)};
    return gir::value{
        a_.builder_.emit_binary(info.kind, lv, rv, result_type, checked, info.saturating),
        result_type};
}

auto arith::compare_out_of_range(const binary_info& info, const operand& lhs, const operand& rhs)
    -> stdx::option<bool> {
    if (info.cls != op_class::EQUALITY && info.cls != op_class::ORDERING) { return stdx::none; }

    const auto outside{[&](const operand& typed, const operand& untyped) -> stdx::option<bool> {
        const auto& type{a_.type_of(typed)};
        const auto  known{a_.comptime_value(untyped)};
        if (!types::is_integer(type.get_kind()) || !known ||
            !types::is_comptime_numeric(a_.type_of(untyped).get_kind())) {
            return stdx::none;
        }

        const auto exact{int_of(a_.comp_.constants(), *known)};
        if (!exact || types::comptime_int_fits(*exact, type, a_.comp_.ptr_bits())) {
            return stdx::none;
        }
        return *exact > big_int{i128{0}};
    }};
    const auto order{[&](gir::instruction_kind kind, bool above) {
        switch (kind) {
        case instruction_kind::EQ: return false;
        case instruction_kind::NE: return true;
        case instruction_kind::LT:
        case instruction_kind::LE: return above;
        default:                   return !above;
        }
    }};
    const auto mirrored{[](gir::instruction_kind kind) {
        switch (kind) {
        case instruction_kind::LT: return instruction_kind::GT;
        case instruction_kind::LE: return instruction_kind::GE;
        case instruction_kind::GT: return instruction_kind::LT;
        case instruction_kind::GE: return instruction_kind::LE;
        default:                   return kind;
        }
    }};
    if (const auto above{outside(lhs, rhs)}) { return order(info.kind, *above); }
    if (const auto above{outside(rhs, lhs)}) { return order(mirrored(info.kind), *above); }
    return stdx::none;
}

auto arith::string_binary(const binary_info& info, const operand& lhs, const operand& rhs)
    -> stdx::option<ip::index> {
    auto&      ctx{a_.comp_.ctx()};
    auto&      byte{ctx.get_int(8, false)};
    const auto text_of{[&](const operand& op) -> stdx::option<std::string> {
        const auto arr{a_.type_of(op).get_data().as_opt<types::array>()};
        const auto known{a_.comptime_value(op)};
        if (!arr || !known || !types::is_same_unqualified(arr->underlying, byte)) {
            return stdx::none;
        }
        return entry{a_}.known_text(*known);
    }};
    const auto l{text_of(lhs)};
    const auto r{l ? text_of(rhs) : stdx::none};
    if (!r) { return stdx::none; }

    auto& pool{a_.comp_.constants()};
    if (info.kind == instruction_kind::ADD && !info.wrapping && !info.saturating) {
        auto  joined{*l + *r};
        auto& type{ctx.get_array(types::mut::CONSTANT, true, joined.size(), byte)};
        return pool.intern(std::move(joined), type);
    }

    const auto         order{*l <=> *r};
    stdx::option<bool> result;
    switch (info.kind) {
    case instruction_kind::EQ: result = order == 0; break;
    case instruction_kind::NE: result = order != 0; break;
    case instruction_kind::LT: result = order < 0; break;
    case instruction_kind::LE: result = order <= 0; break;
    case instruction_kind::GT: result = order > 0; break;
    case instruction_kind::GE: result = order >= 0; break;
    default:                   return stdx::none;
    }

    return pool.intern(*result, a_.builtin(types::type_kind::BOOL));
}

auto arith::binary_as(inst_id inst, types::type& target, const source& src) -> result<operand> {
    // Both sides take the target, then the operator applies to them where they were analyzed
    const auto& d{a_.mod().data_of(inst)};
    // A shift's amount keeps its own type
    const bool shift{binary_info_of(a_.mod().tag_of(inst)).cls == op_class::SHIFT};
    std::vector<std::pair<inst_id, operand>> saved;
    const auto                               restore{gsl::finally([&] {
        for (auto& [i, value] : saved) { a_.values_.insert_or_assign(i, std::move(value)); }
    })};
    for (const auto side : {d.bin.lhs, d.bin.rhs}) {
        if (shift && side == d.bin.rhs) { continue; }
        const auto side_inst{as_inst(side)};
        if (!side_inst) { continue; }
        const auto found{a_.values_.find(*side_inst)};
        if (found == a_.values_.end()) { continue; }
        // A number meeting a vector is broadcast by the operator itself
        if (types::is_vector(target) && !found->second.is<cast_ref>() &&
            !found->second.is<anon_init>() &&
            types::is_numeric(a_.type_of(found->second).get_kind())) {
            continue;
        }

        const auto typed{
            TRY(a_.coerce_to(found->second, target, src, {.what = use_site::kind::STORE}))};
        saved.emplace_back(*side_inst, found->second);
        a_.values_.insert_or_assign(*side_inst, typed);
    }

    return analyze_binary(inst, a_.mod().tag_of(inst));
}

auto arith::widened_arithmetic(ref r, types::type& target, const source& src)
    -> result<stdx::option<gir::value>> {
    const auto inst{as_inst(r)};
    if (!inst || !is_widenable_operator(a_.mod().tag_of(*inst)) || a_.is_comptime()) {
        return stdx::none;
    }

    const auto& d{a_.mod().data_of(*inst)};
    const auto  lhs{TRY(a_.resolve(d.bin.lhs, src))};
    const auto  rhs{TRY(a_.resolve(d.bin.rhs, src))};
    const auto  untyped{[&](const operand& op) {
        return a_.comptime_value(op) && types::is_comptime_numeric(a_.type_of(op).get_kind());
    }};
    if (untyped(lhs) == untyped(rhs)) { return stdx::none; }

    // A builtin's untyped result, like `@sizeOf`'s, meets the typed side at its type
    const auto untyped_inst{as_inst(untyped(lhs) ? d.bin.lhs : d.bin.rhs)};
    if (untyped_inst && a_.mod().tag_of(*untyped_inst) == tag::builtin) { return stdx::none; }

    const auto  widened{[&](const operand& op) -> result<gir::value> {
        if (untyped(op)) {
            return a_.as_runtime(
                TRY(a_.coerce_to(op, target, src, {.what = use_site::kind::STORE})), src);
        }

        const auto value{TRY(a_.as_runtime(op, src))};
        ASSERT(value.type && types::is_integer(value.type->get_kind()) &&
                   types::is_implicit_widenable(*value.type, target),
               "only an integer operand widens to the shared integer type");

        return gir::value{a_.builder_.emit_cast(gir::instruction_kind::WIDEN_CAST, value, target),
                          target};
    }};
    const auto& typed_type{untyped(lhs) ? a_.type_of(rhs) : a_.type_of(lhs)};
    if (!types::is_integer(typed_type.get_kind()) ||
        types::is_same_unqualified(typed_type, target) ||
        !types::is_implicit_widenable(typed_type, target)) {
        return stdx::none;
    }

    const auto lv{TRY(widened(lhs))};
    const auto rv{TRY(widened(rhs))};
    const auto info{binary_info_of(a_.mod().tag_of(*inst))};
    const auto op{semantics::int_op_of(info.kind, info.wrapping, info.saturating)};
    const bool checked{op && checks_overflow(*op, target)};
    return stdx::option<gir::value>{gir::value{
        a_.builder_.emit_binary(info.kind, lv, rv, target, checked, info.saturating), target}};
}

auto arith::fold_into_merge(const binary_info& info,
                            const operand&     lhs,
                            const operand&     rhs,
                            const source&      src) -> result<stdx::option<operand>> {
    // An untyped merge meeting a known untyped value stays untyped
    if (info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING ||
        info.cls == op_class::SHIFT) {
        return stdx::none;
    }

    const bool  merge_left{lhs.is<merge_ref>()};
    const auto  m{merge_left ? lhs.as_opt<merge_ref>() : rhs.as_opt<merge_ref>()};
    const auto& other{merge_left ? rhs : lhs};
    if (!m || other.is<merge_ref>() || !a_.comptime_value(other) ||
        !types::is_comptime_numeric(a_.type_of(other).get_kind())) {
        return stdx::none;
    }

    auto pending{a_.merges_[m->index]};
    if (!a_.merge_is_numeric(*m)) { return stdx::none; }
    TRY(a_.require_runtime(src));
    pending.materialized.reset();
    pending.ops.emplace_back<merge_op>({.info = info, .other = other, .merge_left = merge_left});
    a_.merges_.emplace_back(std::move(pending));
    return stdx::option<operand>{merge_ref{static_cast<u32>(a_.merges_.size() - 1)}};
}

auto arith::compare_tag(const binary_info& info,
                        const operand&     lhs,
                        const operand&     rhs,
                        const source&      src) -> result<stdx::option<operand>> {
    // A tagged union compares its active field against an enum literal
    const bool literal_right{rhs.is<enum_literal>()};
    if (!literal_right && !lhs.is<enum_literal>()) { return stdx::none; }
    const auto& tagged{literal_right ? lhs : rhs};
    const auto  literal{(literal_right ? rhs : lhs).as<enum_literal>()};
    auto&       tagged_type{a_.type_of(tagged)};
    const auto  referent{types::pointee_of(tagged_type)};
    auto&       union_type{referent && tagged_type.get_kind() == types::type_kind::REFERENCE
                               ? *referent
                               : tagged_type};
    if (union_type.get_kind() != types::type_kind::UNION) { return stdx::none; }
    TRY(a_.comp_.require_fields(a_.u_, src, union_type));
    const auto ut{union_type.get_data().as_opt<types::union_t>()};
    if (!ut || ut->is_untagged) { return stdx::none; }
    const auto name{a_.literal_name(literal)};
    const auto index{TRY(a_.field_index(union_type, name, src))};
    if (a_.comp_.indexing(a_.u_)) {
        lsp_index{a_}.note_field(a_.src_of(literal.inst), union_type, index);
    }
    auto& bool_type{a_.builtin(types::type_kind::BOOL)};
    auto& pool{a_.comp_.constants()};

    if (const auto known{a_.comptime_value(tagged)}) {
        const auto un{known_as<ip::union_value>(pool, *known)};
        if (!un && a_.is_unknown(tagged)) {
            return operand{pool.intern(ip::undefined_value{}, bool_type)};
        }
        if (!un) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   "comparing an undefined union's tag at compile time");
        }
        const bool equal{un->active_field == name};
        return operand{pool.intern(info.kind == instruction_kind::EQ ? equal : !equal, bool_type)};
    }

    TRY(a_.require_runtime(src));

    // A reference already is the union's address
    gir::value base;
    if (&union_type == &tagged_type) {
        base = TRY(a_.operand_address(tagged, src)).address;
    } else {
        base = gir::value{TRY(a_.as_runtime(tagged, src)).data, union_type};
    }

    const auto equal{a_.is_active_variant(base, index)};
    if (info.kind == instruction_kind::EQ) { return operand{equal}; }
    return operand{
        gir::value{a_.builder_.emit_unary(instruction_kind::NOT, equal, bool_type), bool_type}};
}

auto arith::compare_pointers(const binary_info& info,
                             const operand&     lhs,
                             const operand&     rhs,
                             const source&      src) -> result<stdx::option<operand>> {
    const auto pointer_like{[&](const operand& op) {
        const auto kind{a_.type_of(op).get_kind()};
        return kind == types::type_kind::POINTER || kind == types::type_kind::NULLPTR;
    }};
    if (!pointer_like(lhs) || !pointer_like(rhs)) { return stdx::none; }

    // Known pointers are equal when they are the same address or both null
    const auto known_l{a_.comptime_value(lhs)};
    const auto known_r{a_.comptime_value(rhs)};
    if (a_.is_comptime() && !a_.gir_fn_ && known_l && known_r &&
        (info.kind == instruction_kind::EQ || info.kind == instruction_kind::NE)) {
        auto&       pool{a_.comp_.constants()};
        const auto& ld{pool.value_at(*known_l).data};
        const auto& rd{pool.value_at(*known_r).data};
        const bool  l_null{ld.is<ip::nullptr_value>()};
        const bool  r_null{rd.is<ip::nullptr_value>()};
        const bool  addresses{(ld.is<ip::address_value>() && rd.is<ip::address_value>()) ||
                              (ld.is<ip::memory_value>() && rd.is<ip::memory_value>()) ||
                              (ld.is<u64>() && rd.is<u64>())};
        const auto  l_dyn{ld.as_opt<ip::dyn_value>()};
        const auto  r_dyn{rd.as_opt<ip::dyn_value>()};
        // A `dyn` is where its object is, whichever table comes with it
        if (l_dyn && r_dyn) {
            const bool equal{l_dyn->data_symbol == r_dyn->data_symbol &&
                             l_dyn->object == r_dyn->object};
            return operand{pool.intern(equal == (info.kind == instruction_kind::EQ),
                                       a_.builtin(types::type_kind::BOOL))};
        }
        const auto l_at{ld.as_opt<ip::address_value>()};
        const auto r_at{rd.as_opt<ip::address_value>()};
        // The elements of a slice of a constant are a copy, which doesn't say where they are
        const bool one_copied{l_at && r_at && l_at->symbol.empty() != r_at->symbol.empty()};
        const bool differ{one_copied && !l_at->pointee.empty() && !r_at->pointee.empty() &&
                          l_at->pointee.front() != r_at->pointee.front()};
        if (one_copied && !differ) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   "Whether these point to the same place is only known when the "
                                   "program runs, as one of them is into a copy of a constant");
        }
        if (l_null || r_null || addresses) {
            const bool named{l_at && r_at && !l_at->symbol.empty()};
            const bool equal{l_null || r_null ? l_null == r_null
                             : named ? l_at->symbol == r_at->symbol && l_at->path == r_at->path
                                     : ld == rd};
            return operand{pool.intern(equal == (info.kind == instruction_kind::EQ),
                                       a_.builtin(types::type_kind::BOOL))};
        }

        // Different kinds of address never name the same object
        return operand{
            pool.intern(info.kind == instruction_kind::NE, a_.builtin(types::type_kind::BOOL))};
    }

    // A runtime body folding a condition compares them at runtime instead
    if (a_.is_comptime()) { return a_.comp_.needs_runtime(a_.u_, src); }
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto l{TRY(a_.as_runtime(lhs, src))};
    const auto r{TRY(a_.as_runtime(rhs, src))};
    return operand{gir::value{a_.builder_.emit_binary(info.kind, l, r, bool_type), bool_type}};
}

auto arith::fold_binary(const binary_info& info,
                        types::type&       peer,
                        const operand&     lhs,
                        const operand&     rhs,
                        const source&      src) -> result<stdx::option<operand>> {
    const auto li{a_.comptime_value(lhs)};
    const auto ri{a_.comptime_value(rhs)};
    if (!li || !ri) { return stdx::none; }
    auto&       pool{a_.comp_.constants()};
    const auto& lv{pool.value_at(*li)};
    const auto& rv{pool.value_at(*ri)};
    auto&       bool_type{a_.builtin(types::type_kind::BOOL)};
    const bool  is_comparison{info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING};
    if (a_.is_unknown(lhs) || a_.is_unknown(rhs)) {
        return operand{pool.intern(ip::undefined_value{}, is_comparison ? bool_type : peer)};
    }

    if (const auto lb{lv.data.as_opt<bool>()}) {
        const auto rb{rv.data.as_opt<bool>()};
        if (!rb) { return stdx::none; }
        switch (info.kind) {
        case instruction_kind::AND: return operand{pool.intern(*lb && *rb, bool_type)};
        case instruction_kind::OR:  return operand{pool.intern(*lb || *rb, bool_type)};
        case instruction_kind::XOR:
        case instruction_kind::NE:  return operand{pool.intern(*lb != *rb, bool_type)};
        case instruction_kind::EQ:  return operand{pool.intern(*lb == *rb, bool_type)};
        case instruction_kind::LT:  return operand{pool.intern(*lb < *rb, bool_type)};
        case instruction_kind::LE:  return operand{pool.intern(*lb <= *rb, bool_type)};
        case instruction_kind::GT:  return operand{pool.intern(*lb > *rb, bool_type)};
        case instruction_kind::GE:  return operand{pool.intern(*lb >= *rb, bool_type)};
        default:                    return stdx::none;
        }
    }

    if (const auto lf{lv.data.as_opt<f128>()}) {
        const auto rf{rv.data.as_opt<f128>()};
        if (!rf) { return stdx::none; }
        return fold_float(info, peer, *lf, *rf);
    }

    const auto l{int_of(lv)};
    const auto r{int_of(rv)};
    if (!l || !r) { return stdx::none; }
    if (is_comparison) {
        return operand{pool.intern(compare(compare_op_of(info.kind), *l, *r), bool_type)};
    }

    // An untyped value has no range to wrap or clamp to, so those operators are the plain ones
    if (peer.get_kind() == types::type_kind::COMPTIME_INT) {
        const auto value{[&] -> stdx::option<big_int> {
            switch (info.kind) {
            case instruction_kind::ADD: return *l + *r;
            case instruction_kind::SUB: return *l - *r;
            case instruction_kind::MUL: return *l * *r;
            case instruction_kind::AND: return *l & *r;
            case instruction_kind::OR:  return *l | *r;
            case instruction_kind::XOR: return *l ^ *r;
            case instruction_kind::DIV:
            case instruction_kind::MOD:
                if (r->is_zero()) { return stdx::none; }
                return info.kind == instruction_kind::DIV ? *l / *r : *l % *r;
            default: return stdx::none;
            }
        }()};
        if (!value) {
            const auto fault{info.kind == instruction_kind::DIV
                                 ? semantics::int_fault::DIVISION_BY_ZERO
                                 : semantics::int_fault::MODULO_BY_ZERO};
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                semantics::describe(fault, {}, a_.comp_.ctx().type_display_name(peer)));
        }

        return operand{intern_int(pool, *value, peer)};
    }

    // Typed overflow/overshift errors, other faults defer to runtime if available
    const auto op{semantics::int_op_of(info.kind, info.wrapping, info.saturating)};
    if (!op) { return stdx::none; }
    const auto domain{a_.domain_of(peer)};
    const auto reported{[&](semantics::int_fault fault) {
        return a_.is_comptime() || fault == semantics::int_fault::OVERFLOW_ ||
               fault == semantics::int_fault::NEGATIVE_SHIFT ||
               fault == semantics::int_fault::SHIFT_TOO_WIDE;
    }};
    if (!folds_exactly(peer)) {
        const auto folded{semantics::fold_wide_int(*op, domain, *l, *r)};
        if (folded) { return operand{intern_int(pool, *folded, peer)}; }
        if (!reported(folded.error())) { return stdx::none; }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            semantics::describe(folded.error(), domain, a_.comp_.ctx().type_display_name(peer)));
    }

    const auto bits{[&](const big_int& v) {
        return semantics::to_domain(
            v.is_negative() ? static_cast<u128>(*v.to_i128()) : *v.to_u128(), domain);
    }};
    const auto folded{semantics::fold_int(*op, domain, bits(*l), bits(*r))};
    if (!folded && reported(folded.error())) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            semantics::describe(folded.error(), domain, a_.comp_.ctx().type_display_name(peer)));
    }

    if (!folded) { return stdx::none; }
    const auto value{domain.is_signed ? big_int{semantics::signed_value(*folded, domain)}
                                      : big_int{semantics::unsigned_value(*folded, domain)}};
    return operand{intern_int(pool, value, peer)};
}

auto arith::fold_float(const binary_info& info, types::type& peer, f128 lhs, f128 rhs)
    -> stdx::option<operand> {
    auto& pool{a_.comp_.constants()};
    if (info.cls == op_class::EQUALITY || info.cls == op_class::ORDERING) {
        const auto order{lhs <=> rhs};
        const bool truth{[&] {
            switch (info.kind) {
            case instruction_kind::EQ: return order == std::partial_ordering::equivalent;
            case instruction_kind::NE: return order != std::partial_ordering::equivalent;
            case instruction_kind::LT: return order == std::partial_ordering::less;
            case instruction_kind::LE:
                return order == std::partial_ordering::less ||
                       order == std::partial_ordering::equivalent;
            case instruction_kind::GT: return order == std::partial_ordering::greater;
            default:
                return order == std::partial_ordering::greater ||
                       order == std::partial_ordering::equivalent;
            }
        }()};
        return operand{pool.intern(truth, a_.builtin(types::type_kind::BOOL))};
    }

    const auto op{[&] -> stdx::option<semantics::float_op> {
        switch (info.kind) {
        case instruction_kind::ADD: return semantics::float_op::ADD;
        case instruction_kind::SUB: return semantics::float_op::SUB;
        case instruction_kind::MUL: return semantics::float_op::MUL;
        case instruction_kind::DIV: return semantics::float_op::DIV;
        case instruction_kind::MOD: return semantics::float_op::REM;
        default:                    return stdx::none;
        }
    }()};
    if (!op || info.wrapping || info.saturating) { return stdx::none; }
    const auto format{types::float_format_of(peer).value_or(float_format::QUAD)};
    const auto value{semantics::fold_float(*op, format, lhs, rhs)};
    return operand{gir::value::constant(pool, value, peer).constant_index()};
}

auto arith::analyze_shift(inst_id            inst,
                          const binary_info& info,
                          const operand&     lhs,
                          const operand&     rhs) -> result<operand> {
    const auto  kind{info.kind};
    const auto& src{a_.src_of(inst)};
    auto&       shifted{a_.type_of(lhs)};
    if (a_.comptime_value(lhs) && a_.comptime_value(rhs)) {
        return fold_shift(info, lhs, rhs, src);
    }

    // An untyped value shifted by a runtime amount takes the type it is used as
    if (shifted.get_kind() == types::type_kind::COMPTIME_INT && a_.comptime_value(lhs)) {
        return cast_ref{inst};
    }

    if (!types::is_integer(shifted.get_kind())) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("Only an integer can be shifted; found '{}'",
                                           a_.comp_.ctx().type_display_name(shifted)));
    }

    TRY(a_.require_runtime(src));
    const auto lv{TRY(a_.as_runtime(lhs, src))};
    gir::value amount{};
    if (const auto index{a_.comptime_value(rhs)}) {
        // An untyped amount takes the shifted type, clamped to its width
        const auto exact{int_of(a_.comp_.constants(), *index)};
        const auto domain{a_.domain_of(shifted)};
        const auto small{exact ? exact->to_i128() : stdx::none};
        if (!small) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("Shift amount is not less than the {}-bit width of the "
                            "shifted value",
                            domain.bits));
        }
        if (!info.wrapping && !info.saturating) {
            if (const auto probe{
                    semantics::fold_int_shift(semantics::int_op::SHL, domain, 0, *small)};
                !probe) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::COMPTIME_EVALUATION_FAILED,
                    semantics::describe(
                        probe.error(), domain, a_.comp_.ctx().type_display_name(shifted)));
            }
        }

        // An amount the shifted type holds stays as written
        const u16  value_bits{static_cast<u16>(domain.is_signed ? domain.bits - 1 : domain.bits)};
        const bool in_range{*small >= 0 &&
                            (value_bits >= 127 || *small <= (i128{1} << value_bits) - 1)};
        const big_int clamped{in_range ? *small : i128{domain.bits}};
        amount = a_.constant(intern_int(a_.comp_.constants(), clamped, shifted), shifted);
    } else if (const auto widened{
                   TRY(widened_arithmetic(a_.mod().data_of(inst).bin.rhs, shifted, src))}) {
        amount = *widened;
    } else {
        amount = TRY(a_.as_runtime(rhs, src));
    }

    const auto op{semantics::int_op_of(kind, info.wrapping, info.saturating)};
    const bool checked{op && checks_overflow(*op, shifted)};
    return gir::value{a_.builder_.emit_binary(kind, lv, amount, shifted, checked, info.saturating),
                      shifted};
}

auto arith::fold_shift(const binary_info& info,
                       const operand&     lhs,
                       const operand&     rhs,
                       const source&      src) -> result<operand> {
    auto&      pool{a_.comp_.constants()};
    auto&      shifted{a_.type_of(lhs)};
    const auto value{int_of(pool, *a_.comptime_value(lhs))};
    const auto amount{int_of(pool, *a_.comptime_value(rhs))};
    if (a_.is_unknown(lhs) || a_.is_unknown(rhs)) {
        return operand{pool.intern(ip::undefined_value{}, shifted)};
    }
    if (!value || !amount) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "shifting an undefined value at compile time");
    }
    // An amount past i128 shifts out every bit just like one past the width
    constexpr auto I128_MAX{static_cast<i128>(~u128{0} >> 1)};
    const auto     small_amount{
        amount->to_i128().value_or(amount->is_negative() ? -I128_MAX - 1 : I128_MAX)};
    const auto fault{[&](semantics::int_fault f, semantics::int_domain domain) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            semantics::describe(f, domain, a_.comp_.ctx().type_display_name(shifted)));
    }};

    // An untyped value shifts exactly, growing as far as the comptime_int limit
    if (shifted.get_kind() == types::type_kind::COMPTIME_INT) {
        if (small_amount < 0) { return fault(semantics::int_fault::NEGATIVE_SHIFT, {}); }
        if (small_amount >= static_cast<i128>(MAX_COMPTIME_INT_BITS)) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("Compile-time integer result exceeds the {}-bit limit "
                            "of comptime_int",
                            MAX_COMPTIME_INT_BITS));
        }

        const auto bits{static_cast<u64>(small_amount)};
        return operand{
            intern_int(pool,
                       info.kind == instruction_kind::SHL ? value->shl(bits) : value->shr(bits),
                       shifted)};
    }

    if (!types::is_integer(shifted.get_kind())) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("Only an integer can be shifted; found '{}'",
                                           a_.comp_.ctx().type_display_name(shifted)));
    }

    const auto op{*semantics::int_op_of(info.kind, info.wrapping, info.saturating)};
    const auto domain{a_.domain_of(shifted)};
    if (!folds_exactly(shifted)) {
        const auto folded{semantics::fold_wide_shift(op, domain, *value, small_amount)};
        if (!folded) { return fault(folded.error(), domain); }
        return operand{intern_int(pool, *folded, shifted)};
    }

    const auto bits{semantics::to_domain(
        value->is_negative() ? static_cast<u128>(*value->to_i128()) : *value->to_u128(), domain)};
    const auto folded{semantics::fold_int_shift(op, domain, bits, small_amount)};
    if (!folded) { return fault(folded.error(), domain); }
    const auto out{domain.is_signed ? big_int{semantics::signed_value(*folded, domain)}
                                    : big_int{semantics::unsigned_value(*folded, domain)}};
    return operand{intern_int(pool, out, shifted)};
}

auto arith::fold_unary(tag t, const operand& value, types::type& type) -> stdx::option<operand> {
    auto&      pool{a_.comp_.constants()};
    const auto index{a_.comptime_value(value)};
    if (!index) { return stdx::none; }
    if (a_.is_unknown(value)) { return operand{pool.intern(ip::undefined_value{}, type)}; }
    const auto& v{pool.value_at(*index)};
    if (t == tag::bool_not) {
        const auto b{v.data.as_opt<bool>()};
        return b ? stdx::option<operand>{operand{pool.intern(!*b, type)}} : stdx::none;
    }

    if (t == tag::pos) { return value; }
    const bool negate{t != tag::bit_not};
    if (const auto f{v.data.as_opt<f128>()}; f && negate) {
        return operand{pool.intern(-*f, type)};
    }

    const auto exact{int_of(v)};
    if (!exact) { return stdx::none; }
    if (type.get_kind() == types::type_kind::COMPTIME_INT) {
        // An untyped `~x` is its two's-complement complement at any width (`-x - 1`)
        const big_int one{i128{1}};
        return operand{intern_int(pool, negate ? -*exact : -*exact - one, type)};
    }

    // `-128i8`'s literal is past `i8`, so it negates exactly before it must fit
    if (negate && !types::comptime_int_fits(*exact, type, a_.comp_.ptr_bits())) {
        return operand{intern_int(pool, -*exact, type)};
    }

    const auto domain{a_.domain_of(type)};
    const auto op{!negate              ? semantics::int_unary_op::NOT
                  : t == tag::neg_wrap ? semantics::int_unary_op::WRAP_NEG
                                       : semantics::int_unary_op::NEG};
    if (!folds_exactly(type)) {
        const auto wide{semantics::fold_wide_unary(op, domain, *exact)};
        if (!wide) { return stdx::none; }
        return operand{intern_int(pool, *wide, type)};
    }

    const auto bits{semantics::to_domain(
        exact->is_negative() ? static_cast<u128>(*exact->to_i128()) : *exact->to_u128(), domain)};
    const auto folded{semantics::fold_int_unary(op, domain, bits)};
    if (!folded) { return stdx::none; }
    const auto out{domain.is_signed ? big_int{semantics::signed_value(*folded, domain)}
                                    : big_int{semantics::unsigned_value(*folded, domain)}};
    return operand{intern_int(pool, out, type)};
}

auto arith::analyze_int_only(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    auto        value{TRY(a_.resolve_value(a_.mod().data_of(inst).un.operand, src))};
    const auto& type{a_.type_of(value)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    if (!types::is_integer(type.get_kind()) && type.get_kind() != types::type_kind::COMPTIME_INT) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("`++` and `--` work on integers only; found '{}'",
                                           a_.comp_.ctx().type_display_name(type)));
    }
    return value;
}

auto arith::analyze_unary(inst_id inst, tag t) -> result<operand> {
    const auto& d{a_.mod().data_of(inst)};
    auto        operand_value{TRY(a_.resolve_value(d.un.operand, a_.src_of(inst)))};
    if (t == tag::bool_not) {
        operand_value = TRY(a_.as_condition(operand_value, a_.src_of(inst)));
    }

    // An inferred cast's operand waits for the type the result is used as
    if (operand_value.is<cast_ref>() && t != tag::bool_not) { return cast_ref{inst}; }
    return unary_of(inst, t, operand_value);
}

auto arith::unary_as(inst_id inst, types::type& target, const source& src) -> result<operand> {
    const auto& d{a_.mod().data_of(inst)};
    const auto  operand_value{TRY(a_.resolve_value(d.un.operand, src))};
    const auto  cast{operand_value.as_opt<cast_ref>()};
    if (!cast) { return unary_of(inst, a_.mod().tag_of(inst), operand_value); }
    return unary_of(inst, a_.mod().tag_of(inst), TRY(a_.cast_target_inferred(*cast, target)));
}

auto arith::unary_of(inst_id inst, tag t, const operand& operand_value) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    auto&       type{a_.type_of(operand_value)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    auto& pool{a_.comp_.constants()};
    if (vectors{a_}.vector_read(type)) { return vectors{a_}.vector_unary(t, operand_value, src); }

    if (const auto called{TRY(operators{a_}.unary(inst, t, operand_value, src))}) {
        return *called;
    }
    const bool negates{t == tag::neg || t == tag::neg_wrap || t == tag::bit_not};
    // A reference is read for what it refers to, as a side of a binary operator is
    if (negates && type.get_kind() == types::type_kind::REFERENCE && !a_.comp_.checking_bounds()) {
        const auto read{TRY(read_reference(operand_value, src))};
        if (a_.type_of(read).get_kind() != types::type_kind::REFERENCE) {
            return unary_of(inst, t, read);
        }
    }
    if (negates && a_.comp_.checking_bounds()) {
        bounded_bodies checked{a_};
        if (const auto standing{TRY(checked.stand_in_unary(inst, t, operand_value, src))}) {
            return *standing;
        }
    }

    // A lane read from a known vector folds, since the vector's value is still known once built
    if (operand_value.is<gir::value>()) {
        if (const auto built{a_.built_value(operand_value)}) {
            if (const auto folded{fold_unary(t, operand{*built}, type)}) { return *folded; }
        }
    }

    switch (t) {
    case tag::pos:
        if (!types::is_numeric(type.get_kind())) { break; }
        return operand_value;
    case tag::bool_not: {
        // `!p` of a pointer tests it against null, at runtime even when the pointer is known
        if (const auto known{a_.comptime_value(operand_value)};
            type.get_kind() == types::type_kind::POINTER && known && a_.is_comptime()) {
            const bool null{known_is<ip::nullptr_value>(pool, *known)};
            return operand{pool.intern(null, a_.builtin(types::type_kind::BOOL))};
        }

        if (type.get_kind() == types::type_kind::POINTER) {
            TRY(a_.require_runtime(src));
            auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
            const auto v{TRY(a_.as_runtime(operand_value, src))};
            const auto null{a_.constant(pool.intern(ip::nullptr_value{}, type), type)};
            return gir::value{a_.builder_.emit_binary(instruction_kind::EQ, v, null, bool_type),
                              bool_type};
        }

        if (!is_bool(type)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::OPERATOR_TYPE_MISMATCH,
                                   fmt::format("operator '!' expects a 'bool' operand; found '{}'",
                                               a_.comp_.ctx().type_display_name(type)));
        }
        if (const auto folded{fold_unary(t, operand_value, type)}) { return *folded; }

        TRY(a_.require_runtime(src));
        const auto v{TRY(a_.as_runtime(operand_value, src))};
        return gir::value{a_.builder_.emit_unary(instruction_kind::NOT, v, type), type};
    }
    case tag::neg:
    case tag::neg_wrap:
    case tag::bit_not:  {
        const bool negate{t != tag::bit_not};
        if (t == tag::neg_wrap && types::is_numeric(type.get_kind()) && !is_int_like(type)) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::OPERATOR_TYPE_MISMATCH,
                fmt::format("operator '-%' expects an integer operand; found '{}'",
                            a_.comp_.ctx().type_display_name(type)));
        }
        if (!(negate ? types::is_numeric(type.get_kind()) : is_int_like(type))) { break; }
        if (const auto index{a_.comptime_value(operand_value)}) {
            const auto& v{pool.value_at(*index)};
            if (!v.data.is<f128>() && !int_of(v)) { break; }
            if (const auto folded{fold_unary(t, operand_value, type)}) { return *folded; }

            // A known value that can't be negated in its type overflows on every run
            if (t == tag::neg && types::is_signed_integer(type)) {
                return a_.comp_.report(a_.u_,
                                       src,
                                       sema::error::COMPTIME_EVALUATION_FAILED,
                                       semantics::describe(semantics::int_fault::OVERFLOW_,
                                                           a_.domain_of(type),
                                                           a_.comp_.ctx().type_display_name(type)));
            }
        }

        TRY(a_.require_runtime(src));
        const auto v{TRY(a_.as_runtime(operand_value, src))};
        auto&      result_type{a_.type_of(operand{v})};
        if (!negate) {
            return gir::value{a_.builder_.emit_unary(instruction_kind::BITNOT, v, result_type),
                              result_type};
        }

        if (types::is_integer(result_type.get_kind()) && !types::is_signed_integer(result_type)) {
            if (t != tag::neg_wrap) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::OPERATOR_TYPE_MISMATCH,
                    fmt::format("operator '-' can't negate the unsigned '{}'; use '-%' to wrap",
                                a_.comp_.ctx().type_display_name(result_type)));
            }

            // `NEG` is signed-only, so an unsigned `-%x` is the wrapping `0 -% x` it means
            const auto zero{
                a_.constant(intern_int(pool, big_int{i128{0}}, result_type), result_type)};
            return gir::value{a_.builder_.emit_binary(instruction_kind::SUB, zero, v, result_type),
                              result_type};
        }

        const bool checked{t == tag::neg && a_.runtime_safety() &&
                           types::is_integer(result_type.get_kind()) &&
                           !gir::checks::checks_of(semantics::int_unary_op::NEG,
                                                   types::is_signed_integer(result_type))
                                .empty()};
        return gir::value{a_.builder_.emit_unary(instruction_kind::NEG, v, result_type, checked),
                          result_type};
    }
    default: break;
    }

    const auto spelling{[&] -> std::string_view {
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
                           fmt::format("operator '{}' cannot be applied to type '{}'",
                                       spelling,
                                       a_.comp_.ctx().type_display_name(type)));
}

auto arith::bool_slot(inst_id inst, bool is_and) -> gir::value {
    auto& bool_type{a_.builtin(types::type_kind::BOOL)};
    auto& pool{a_.comp_.constants()};

    // Made before the left side was analyzed, when it lowered to any instruction
    if (const auto made{a_.bool_slots_.find(inst)}; made != a_.bool_slots_.end()) {
        const auto slot{made->second};
        a_.bool_slots_.erase(made);
        return slot;
    }

    const auto slot{a_.builder_.emit_alloca(bool_type)};
    a_.builder_.emit_store(slot, a_.constant(pool.intern(!is_and, bool_type), bool_type));
    return gir::value{slot, bool_type};
}

auto arith::start_bool_ops(inst_id inst) -> void {
    // The default is stored before the left side runs, the outermost `and` / `or` first
    for (const auto op : a_.comp_.bool_ops_starting_at(a_.u_, inst)) {
        if (!a_.bool_slots_.contains(op)) {
            a_.bool_slots_.insert_or_assign(op,
                                            bool_slot(op, a_.mod().tag_of(op) == tag::bool_and));
        }
    }
}

auto arith::analyze_bool_op(inst_id inst, bool is_and) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  lhs_ref{*rec.ref_field()};
    const auto  rhs_body{rec.body_field()};
    // A reference side is read for the `bool` it refers to, as other operators read one
    const auto given{TRY(a_.resolve_value(lhs_ref, src))};
    auto       lhs{TRY(read_reference(TRY(a_.as_condition(given, src)), src))};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};

    // Both sides of a vector `and` / `or` run, combining lane by lane
    if (const auto vec{vectors{a_}.vector_read(a_.type_of(lhs))};
        vec && is_bool(types::vector_of(*vec)->underlying)) {
        a_.bool_slots_.erase(inst);
        const auto out{TRY(a_.analyze_body(rhs_body))};
        if (!out.yielded) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_CONTROL_FLOW,
                "A vector `and` or `or` runs both sides, so its right side can't "
                "return or break");
        }
        const binary_info info{.kind = is_and ? instruction_kind::AND : instruction_kind::OR,
                               .cls  = op_class::BITWISE};
        return vectors{a_}.vector_binary(info, lhs, *out.yielded, src);
    }

    // A pointer side holds when it isn't null
    const auto is_pointer{
        [&](const operand& op) { return a_.type_of(op).get_kind() == types::type_kind::POINTER; }};
    const auto as_bool{[&](const operand& given) -> result<operand> {
        const auto op{TRY(read_reference(given, src))};
        if (is_pointer(op) && !a_.is_comptime()) { return operand{TRY(a_.condition(op, src))}; }
        return a_.coerce_to(op, bool_type, src, {.what = use_site::kind::STORE});
    }};
    if (!is_bool(a_.type_of(lhs)) && (!is_pointer(lhs) || a_.is_comptime())) {
        auto& found{a_.type_of(lhs)};
        if (found.is_poison()) { return stdx::err{stop::POISON}; }
        const auto name{is_and ? "and" : "or"};
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            vectors{a_}.vector_read(found)
                ? fmt::format("operator '{}' needs 'bool' lanes; found '{}'",
                              name,
                              a_.comp_.ctx().type_display_name(found))
                : fmt::format("operator '{}' expects 'bool' operands; found '{}'",
                              name,
                              a_.comp_.ctx().type_display_name(found)));
    }
    auto& pool{a_.comp_.constants()};

    // A known left side decides alone, or leaves the right side as the result
    if (const auto index{is_pointer(lhs) ? stdx::none : a_.comptime_value(lhs)}) {
        const auto known{known_as<bool>(pool, *index)};
        if (!known && a_.is_unknown(lhs)) {
            DISCARD(a_.index_unjudged(rhs_body));
            return operand{pool.intern(ip::undefined_value{}, bool_type)};
        }
        if (!known) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   fmt::format("operator '{}' can't branch on an undefined 'bool'",
                                               is_and ? "and" : "or"));
        }
        if (*known != is_and) { return lhs; }
        const auto out{TRY(a_.analyze_body(rhs_body))};

        // A right side that returns or traps leaves nothing after it to read the result
        if (a_.jump_ || a_.terminated()) { return operand{pool.intern(!is_and, bool_type)}; }
        ASSERT(out.yielded, "a right side that doesn't jump or trap yields its value");
        auto rhs{TRY(as_bool(*out.yielded))};
        if (a_.is_comptime() || !a_.gir_fn_ || a_.comptime_value(rhs)) { return rhs; }

        // A runtime body keeps the result in its slot, where both paths meet at one load
        const auto slot{bool_slot(inst, is_and)};
        a_.builder_.emit_store(slot, TRY(a_.as_runtime(rhs, src)));
        return gir::value{a_.builder_.emit_load(slot, bool_type), bool_type};
    }

    TRY(a_.require_runtime(src));
    const auto cond{is_pointer(lhs) ? TRY(a_.condition(lhs, src)) : TRY(a_.as_runtime(lhs, src))};
    const auto slot{bool_slot(inst, is_and)};
    const auto rhs_seg{a_.new_segment()};
    const auto merge{a_.new_segment()};
    if (is_and) {
        a_.builder_.emit_cond_goto(cond, rhs_seg, merge);
    } else {
        a_.builder_.emit_cond_goto(cond, merge, rhs_seg);
    }

    a_.switch_to(rhs_seg);
    const auto out{[&] {
        const auto branch{a_.runtime_branch()};
        return a_.analyze_body(rhs_body);
    }()};
    if (!out) { return stdx::err{out.error()}; }

    // A right side that returns or traps leaves the short-circuit result as the only one
    if (a_.terminated()) {
        a_.switch_to(merge);
        return gir::value{a_.builder_.emit_load(slot, bool_type), bool_type};
    }
    ASSERT(out->yielded, "a right side whose segment goes on yields its value");

    const auto rhs{TRY(as_bool(*out->yielded))};
    a_.builder_.emit_store(slot, TRY(a_.as_runtime(rhs, src)));
    a_.emit_goto(merge);
    a_.switch_to(merge);
    return gir::value{a_.builder_.emit_load(slot, bool_type), bool_type};
}

auto arith::stepped_alignment(stdx::option<types::alignment> had,
                              types::type&                   item,
                              const operand&                 count,
                              const source& src) -> result<stdx::option<types::alignment>> {
    if (!had) { return stdx::option<types::alignment>{}; }

    // Stepping `n` items keeps address & `n * @sizeOf(T)`'s alignment (or `@sizeOf(T)`)
    TRY(a_.layout_ready(item, src));
    const auto layout{a_.comp_.ctx().target_info.layout};
    const u64  size{gir::size_of(item, layout)};
    u64        step{size};
    if (const auto known{a_.comptime_value(count)}) {
        if (const auto n{int_of(a_.comp_.constants(), *known)}) {
            if (const auto by{n->to_u128()}) { step = static_cast<u64>(*by * size); }
        }
    }
    const u64 whole{types::to_bytes(*had)};
    const u64 kept{step == 0 ? whole : std::min(whole, step & (~step + 1))};
    return kept == gir::align_of(item, layout)
               ? stdx::option<types::alignment>{}
               : stdx::option<types::alignment>{types::make_alignment(kept)};
}

auto arith::stepped_pointer(types::type& ptr_type, const operand& count, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto pointer{ptr_type.get_data().as_opt<types::pointer>()};
    if (!pointer || !pointer->alignment) { return &ptr_type; }
    const auto kept{TRY(stepped_alignment(pointer->alignment, pointer->underlying, count, src))};
    return &a_.comp_.ctx().get_pointer_like(
        *pointer, ptr_type.get_key().get_mut(), pointer->underlying, kept);
}

} // namespace ghoti::sema::analysis
