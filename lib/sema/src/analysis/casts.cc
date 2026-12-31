#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "addresses.hh"
#include "arith.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "dyn.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/semantics.hh"
#include "heap_bytes.hh"
#include "left_out.hh"
#include "module/sema/error.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types/aggregates.hh"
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

namespace {

// Whether `t` is a `^dyn I`, which holds its object's vtable as well as its address
[[nodiscard]] auto is_dyn_pointer(const types::type& t) -> bool {
    const auto pointee{types::pointee_of(t)};
    return pointee && pointee->get_kind() == types::type_kind::DYN;
}

// An `extern fn` value, a thin code pointer that the pointer casts treat as an address
[[nodiscard]] auto is_code_pointer(const types::type& t) -> bool {
    const auto fn{t.get_data().as_opt<types::function>()};
    return fn && !fn->erased;
}

using gir::instruction_kind;
using syntax::builtin_t;

// The low `width` bits of `value` as an unsigned integer
[[nodiscard]] auto bit_pattern(const big_int& value, u64 width) -> big_int {
    return wrap_int(value, width, false);
}

// A cast that may leave its target to the type it is used as: `let x: u8 = @intCast(y)`
[[nodiscard]] constexpr auto infers_target(builtin_t which) noexcept -> bool {
    switch (which) {
    case builtin_t::INT_CAST:
    case builtin_t::TRUNCATE:
    case builtin_t::BIT_CAST:
    case builtin_t::INT_FROM_BOOL:
    case builtin_t::FROM_BACKING_INT:
    case builtin_t::INT_FROM_FLOAT:
    case builtin_t::FLOAT_FROM_INT:
    case builtin_t::FLOAT_CAST:
    case builtin_t::PTR_FROM_INT:
    case builtin_t::PTR_CAST:
    case builtin_t::ALIGN_CAST:
    case builtin_t::SPLAT:            return true;
    default:                          return false;
    }
}

[[nodiscard]] auto is_float_like(const types::type& t) noexcept -> bool {
    return types::is_float(t.get_kind()) || t.get_kind() == types::type_kind::COMPTIME_FLOAT;
}

// A scalar whose bits `@bitCast` reinterprets directly
[[nodiscard]] auto has_fixed_bit_layout(const types::type& t) noexcept -> bool {
    switch (t.get_kind()) {
    case types::type_kind::INT:
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE:
    case types::type_kind::BOOL:
    case types::type_kind::F16:
    case types::type_kind::F32:
    case types::type_kind::F64:
    case types::type_kind::F80:
    case types::type_kind::F128:
    case types::type_kind::POINTER: return true;
    default:                        return false;
    }
}

} // namespace

auto analyzer::builtin_cast(inst_id inst, builtin_t which, gsl::span<const ref> args)
    -> result<operand> {
    const auto& src{src_of(inst)};
    if (infers_target(which)) {
        if (args.empty() || args.size() > 2) {
            return comp_.report(
                u_,
                src,
                sema::error::ARITY_MISMATCH,
                fmt::format("Builtin expects 1 or 2 arguments, found {}", args.size()));
        }

        // The target is the type the cast is used as, once it is
        if (args.size() == 1) { return cast_ref{inst}; }
        auto& target{*TRY(resolve_type(args[0], src))};
        return apply_cast(inst, which, target, args[1]);
    }

    const auto expect{[&](usize count) -> result<void> {
        if (args.size() == count) { return {}; }
        return comp_.report(
            u_,
            src,
            sema::error::ARITY_MISMATCH,
            fmt::format("Builtin expects {} arguments, found {}", count, args.size()));
    }};
    if (which == builtin_t::SLICE_FROM_PTR) {
        TRY(expect(2));
        return slice_from_ptr(inst, args[0], args[1]);
    }
    TRY(expect(1));
    return unary_cast(inst, which, args[0]);
}

auto analyzer::cast_target_inferred(cast_ref cast, stdx::option<types::type&> target)
    -> result<operand> {
    const auto& src{src_of(cast.inst)};
    if (cast.waiting) {
        return at_place(
            cast.inst, target, [&] { return left_out{*this}.call_as(cast, target, src); });
    }
    if (mod().tag_of(cast.inst) != tag::builtin) {
        // An operand left without a type by its call has one by its defaults, which the rest takes
        if (!target) {
            stdx::option<std::pair<inst_id, operand>> waits;
            uir::each_operand(
                mod(),
                cast.inst,
                [&](ref r) {
                    const auto from{as_inst(r)};
                    const auto held{from ? values_.find(*from) : values_.end()};
                    if (!waits && held != values_.end() && waits_within(held->second)) {
                        waits.emplace(*from, held->second);
                    }
                },
                [](auto) {});
            if (waits) {
                const auto made{TRY(settled(waits->second, src, waits->first))};
                values_.insert_or_assign(waits->first, made);
                auto&      type{type_of(made)};
                const auto t{mod().tag_of(cast.inst)};
                const bool unary{t == tag::neg || t == tag::neg_wrap || t == tag::bit_not ||
                                 t == tag::pos};
                return unary ? arith{*this}.unary_as(cast.inst, type, src)
                             : arith{*this}.binary_as(cast.inst, type, src);
            }
        }
        // A shifted untyped value with no type to take is an `i32`
        const auto t{mod().tag_of(cast.inst)};
        if (!target &&
            (t == tag::shl || t == tag::shl_wrap || t == tag::shl_sat || t == tag::shr)) {
            return arith{*this}.binary_as(cast.inst, comp_.ctx().get_int(32, true), src);
        }

        if (!target) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                "cannot infer the type of an inferred cast meeting an untyped value");
        }

        if (t == tag::neg || t == tag::neg_wrap || t == tag::bit_not || t == tag::pos) {
            return arith{*this}.unary_as(cast.inst, *target, src);
        }

        return arith{*this}.binary_as(cast.inst, *target, src);
    }

    auto       rec{record(cast.inst)};
    const auto which{static_cast<builtin_t>(rec.u32_field())};
    const auto operand_ref{rec.refs_field().front()};

    // Only `@intFromBool` has a target of its own to fall back on (u1)
    if (!target && which == builtin_t::INT_FROM_BOOL) {
        auto&      bit{comp_.ctx().get_int(1, false)};
        const auto from{TRY(resolve_value(operand_ref, src))};
        if (const auto vec{types::vector_of(type_of(from))}) {
            target.emplace(comp_.ctx().get_vector(types::mut::CONSTANT, vec->len, bit));
        } else {
            target.emplace(bit);
        }
    }

    if (!target) {
        const auto name{syntax::builtin_name(which)};
        if (which == builtin_t::SPLAT) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "'@splat': needs a vector or array result type");
        }

        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("cannot infer the target type of '{}' here; write '{}(T, x)'", name, name));
    }

    if (which == builtin_t::AS) { return as_to(*target, operand_ref, src); }
    if (which == builtin_t::DYN_CAST) {
        return dyn_objects{*this}.dyn_cast_to(
            *target, true, src, operand_ref, arg_src(src, 0).value_or(src), src);
    }
    return apply_cast(cast.inst, which, *target, operand_ref);
}

auto analyzer::arg_src(const source& call_src, usize index) const -> stdx::option<source> {
    const auto node{call_src.as_opt<ast::node_id>()};
    const auto expr{node ? u_.source->ast.get_as_opt<ast::call_expr>(*node) : stdx::none};
    if (!expr || index >= expr->arguments.size()) { return stdx::none; }
    const auto arg{expr->arguments[index].as_opt<ast::expr_handle>()};
    return arg ? stdx::option<source>{source{*arg}} : stdx::none;
}

auto analyzer::cast_operand_src(inst_id call, ref operand_ref) const -> source {
    // A name's use is located by the call's argument, since its ref is the binding it names
    const auto& src{src_of(call)};
    auto        rec{record(call)};
    rec.skip_u32();
    const auto args{rec.refs_field()};
    if (const auto at{std::ranges::find(args, operand_ref)}; at != args.end()) {
        if (const auto arg{arg_src(src, static_cast<usize>(at - args.begin()))}) { return *arg; }
    }

    if (const auto i{as_inst(operand_ref)}) { return src_of(*i); }
    return src;
}

auto analyzer::folds_whole(builtin_t          which,
                           const types::type& from,
                           const types::type& target) noexcept -> bool {
    switch (which) {
    case builtin_t::INT_FROM_FLOAT:
    case builtin_t::FLOAT_FROM_INT:
    case builtin_t::FLOAT_CAST:
    case builtin_t::FROM_BACKING_INT: return true;

    // An untyped operand has no width to reinterpret, so it folds into any scalar
    case builtin_t::BIT_CAST:
        return types::is_comptime_numeric(from.get_kind()) && has_fixed_bit_layout(target);
    default: return false;
    }
}

auto analyzer::apply_cast(inst_id inst, builtin_t which, types::type& target, ref operand_ref)
    -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  name{syntax::builtin_name(which)};
    auto        value{TRY(cast_operand(operand_ref, src))};

    // `@splat`'s operand takes the element type of its result, so an inferred cast there has one
    if (which == builtin_t::SPLAT && value.is<cast_ref>()) {
        const auto arr{target.get_data().as_opt<types::array>()};
        if (arr || types::is_vector(target)) {
            auto& elem{arr ? arr->underlying : types::lane_type_of(target)};
            value = TRY(coerce_to(
                value, elem, cast_operand_src(inst, operand_ref), {.what = use_site::kind::STORE}));
        }
    }

    // `@fromBackingInt`'s operand takes its target's backing integer
    if (which == builtin_t::FROM_BACKING_INT && value.is<cast_ref>()) {
        if (const auto backing{comp_.ctx().backing_int_type(target, comp_.ptr_bits())}) {
            value = TRY(coerce_to(value,
                                  *backing,
                                  cast_operand_src(inst, operand_ref),
                                  {.what = use_site::kind::STORE}));
        }
    }

    if (value.is<cast_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' gives its operand no type to take; write the inner "
                                        "cast's type`",
                                        name));
    }
    if (const auto known{comptime_value(value)};
        which == builtin_t::SPLAT && known && comp_.constants().is_type(*known)) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'@splat': expects a value, but was given the type '{}'",
                        comp_.ctx().type_display_name(comp_.constants().type_at(*known))));
    }

    auto& from{type_of(value)};
    if (from.is_poison() || target.is_poison()) { return stdx::err{stop::POISON}; }
    // A type written in the cast alone, as `packed struct { ... }`, is laid out before its bits
    TRY(comp_.require_fields(u_, src, target));
    TRY(reject_runtime_to_comptime(value, target, src));

    if (which != builtin_t::SPLAT && which != builtin_t::BIT_CAST &&
        (types::is_vector(from) || types::is_vector(target))) {
        return vector_cast(which, value, target, src, cast_operand_src(inst, operand_ref));
    }

    // `@splat` puts its operand in every lane of the vector/element of the array it is used as
    if (which == builtin_t::SPLAT) {
        if (target.get_data().is<types::array>()) {
            return vectors{*this}.splat_array(value, target, src);
        }
        if (!types::is_vector(target)) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("'@splat' needs a vector or array result; found '{}'",
                                            comp_.ctx().type_display_name(target)));
        }

        return vectors{*this}.splat(value, target, src);
    }

    const auto operand_src{cast_operand_src(inst, operand_ref)};
    const auto mismatch{[&](std::string message) -> stdx::err<stop> {
        return comp_.report(u_, src, sema::error::TYPE_MISMATCH, std::move(message));
    }};
    const auto display{[&](const types::type& t) { return comp_.ctx().type_display_name(t); }};
    if (from.get_kind() == types::type_kind::UNDEFINED) {
        return mismatch(fmt::format("'{}' has no value to convert in 'undefined'; assign "
                                    "'undefined' directly instead",
                                    name));
    }

    // The operand's and target's kinds each cast accepts
    switch (which) {
    case builtin_t::INT_CAST:
        if (!is_int_like(target)) {
            return mismatch(fmt::format("`@intCast` target must be an integer type; found '{}'",
                                        display(target)));
        }
        if (!is_int_like(from)) {
            return mismatch(fmt::format("`@intCast` operand must be an integer type; found '{}'",
                                        display(from)));
        }
        break;
    case builtin_t::TRUNCATE:
        if (target.get_kind() == types::type_kind::COMPTIME_INT) {
            return mismatch("`@truncate` target 'comptime_int' has no width to truncate to; use "
                            "`@intCast`");
        }
        if (!types::is_integer(target.get_kind())) {
            return mismatch(fmt::format("`@truncate` target must be an integer type; found '{}'",
                                        display(target)));
        }
        if (!types::is_integer(from.get_kind())) {
            return mismatch(fmt::format("`@truncate` operand must be an integer type; found '{}'",
                                        display(from)));
        }
        if (domain_of(target).bits > domain_of(from).bits) {
            return mismatch(
                fmt::format("`@truncate` target type '{}' is wider than '{}'; use `@as` instead",
                            display(target),
                            display(from)));
        }
        break;
    case builtin_t::INT_FROM_BOOL:
        if (!types::is_integer(target.get_kind())) {
            return mismatch(fmt::format("`@intFromBool` target must be an integer type; found '{}'",
                                        display(target)));
        }
        if (from.get_kind() != types::type_kind::BOOL) {
            return mismatch(fmt::format("`@intFromBool` operand must be of type 'bool'; found '{}'",
                                        display(from)));
        }
        break;
    case builtin_t::INT_FROM_FLOAT:
        if (!is_int_like(target)) {
            return mismatch(fmt::format(
                "`@intFromFloat` target must be an integer type; found '{}'", display(target)));
        }
        if (!is_float_like(from)) {
            return mismatch(
                fmt::format("`@intFromFloat` operand must be a float; found '{}'", display(from)));
        }
        break;
    case builtin_t::FLOAT_FROM_INT:
        if (!is_float_like(target)) {
            return mismatch(fmt::format("`@floatFromInt` target must be a float type; found '{}'",
                                        display(target)));
        }
        if (!is_int_like(from)) {
            return mismatch(fmt::format("`@floatFromInt` operand must be an integer; found '{}'",
                                        display(from)));
        }
        break;
    case builtin_t::FLOAT_CAST:
        if (!is_float_like(target)) {
            return mismatch(fmt::format("`@floatCast` target must be a float type; found '{}'",
                                        display(target)));
        }
        if (types::is_integer(from.get_kind())) {
            return mismatch(fmt::format("`@floatCast` operand must be a float; found '{}'; use "
                                        "`@floatFromInt` instead",
                                        display(from)));
        }
        if (!is_float_like(from) && from.get_kind() != types::type_kind::COMPTIME_INT) {
            return mismatch(
                fmt::format("`@floatCast` operand must be a float; found '{}'", display(from)));
        }
        break;
    case builtin_t::BIT_CAST:         TRY(check_bit_cast(from, target, src)); break;
    case builtin_t::FROM_BACKING_INT: {
        const auto backing{comp_.ctx().backing_int_type(target, comp_.ptr_bits())};
        const auto un{target.get_data().as_opt<types::union_t>()};
        if (!backing || (un && !un->is_bit_packed())) {
            return mismatch(fmt::format("`@fromBackingInt` target must be an enum or a packed "
                                        "struct or union; found '{}'",
                                        display(target)));
        }

        if (from.get_kind() != types::type_kind::COMPTIME_INT &&
            !(types::is_integer(from.get_kind()) && types::is_assignable(from, *backing))) {
            return mismatch(fmt::format("`@fromBackingInt` operand must be an integer "
                                        "assignable to '{}', the backing integer of '{}'; "
                                        "found '{}'",
                                        display(*backing),
                                        display(target),
                                        display(from)));
        }
        break;
    }
    case builtin_t::PTR_CAST:
    case builtin_t::ALIGN_CAST:
        if (target.get_kind() != types::type_kind::POINTER &&
            (which != builtin_t::PTR_CAST || !is_code_pointer(target))) {
            return mismatch(fmt::format(
                "'{}' target type must be a pointer; found '{}'", name, display(target)));
        }
        if (from.get_kind() != types::type_kind::POINTER &&
            (which != builtin_t::PTR_CAST || !is_code_pointer(from))) {
            return mismatch(fmt::format("'{}' operand must be a pointer; found '{}'{}",
                                        name,
                                        display(from),
                                        from.get_kind() == types::type_kind::REFERENCE
                                            ? " (did you mean `^` instead of `&`?)"
                                            : ""));
        }
        // Only a coercion from the object's own type knows which table goes with it
        if (is_dyn_pointer(target) && !is_dyn_pointer(from)) {
            return mismatch(fmt::format("'{}' can't make a '{}' of a '{}', which has no vtable; "
                                        "a pointer to a type that implements the interface "
                                        "converts to it with no cast",
                                        name,
                                        display(target),
                                        display(from)));
        }
        if (which == builtin_t::PTR_CAST && from.get_kind() == types::type_kind::POINTER &&
            target.get_kind() == types::type_kind::POINTER && from.is_constant() &&
            !target.is_constant()) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_CONST_CAST,
                                "Cannot cast away const from pointer without @constCast");
        }
        break;
    case builtin_t::PTR_FROM_INT:
        if (target.get_kind() != types::type_kind::POINTER && !is_code_pointer(target)) {
            return mismatch(fmt::format("Expected a pointer type; found '{}'", display(target)));
        }
        if (!types::is_integer(from.get_kind()) &&
            from.get_kind() != types::type_kind::COMPTIME_INT) {
            return mismatch(fmt::format(
                "`@ptrFromInt` operand must be an integer address; found '{}'", display(from)));
        }
        break;
    default: UNREACHABLE("`apply_cast` checks only the casts `builtin_cast` sends it");
    }

    // A known operand folds at compile time, while a runtime body folds only the conversions
    // `folds_whole` names, keeping the rest as casts of a constant
    const auto known{comptime_value(value)};
    // A `dyn` known at compile time casts to where its object is, as one does at runtime
    if (known && is_comptime() && which == builtin_t::PTR_CAST && is_dyn_pointer(from) &&
        !is_dyn_pointer(target)) {
        auto&      pool{comp_.constants()};
        const auto dyn{known_as<ip::dyn_value>(pool, *known)};
        if (dyn && dyn->object) {
            const auto object{*dyn->object};
            auto&      to_object{comp_.ctx().get_pointer(
                from.get_key().get_mut(), *types::pointee_of(*pool.value_at(object).type))};
            const auto held{pool.intern(ip::value_data{pool.value_at(object).data}, to_object)};
            return fold_cast(which, held, to_object, target, src, operand_src);
        }
    }
    if (known && (is_comptime() || folds_whole(which, from, target))) {
        return fold_cast(which, *known, from, target, src, operand_src);
    }

    TRY(require_runtime(src));
    if (!known && folds_whole(which, from, target)) {
        if (const auto folded{speculated_operand(operand_ref, src)}) {
            return fold_cast(which, *folded, type_of(operand{*folded}), target, src, operand_src);
        }
    }

    // A known untyped operand is cast as itself, rather than through its default type
    auto runtime{known && types::is_comptime_numeric(from.get_kind())
                     ? constant(*known, from)
                     : TRY(as_runtime(value, src))};
    switch (which) {
    case builtin_t::INT_CAST: {
        // An operand known at compile time is checked there instead of guarded
        const auto checked{known ? known : speculated_operand(operand_ref, src)};
        if (checked) {
            DISCARD(TRY(fold_cast(which, *checked, from, target, src, operand_src)));
        } else {
            TRY(int_cast_guard(runtime, target, operand_src));
        }

        return cast_value(instruction_kind::INT_CAST, runtime, target);
    }
    case builtin_t::TRUNCATE:      return cast_value(instruction_kind::TRUNC_CAST, runtime, target);
    case builtin_t::INT_FROM_BOOL: return cast_value(instruction_kind::INT_CAST, runtime, target);
    case builtin_t::BIT_CAST:      {
        // An untyped integer takes every bit of the target, signed when it is negative
        if (known && from.get_kind() == types::type_kind::COMPTIME_INT) {
            const auto layout{comp_.ctx().target_info.layout};
            const auto bits{gir::size_of(target, layout) * 8};
            const auto exact{*int_of(comp_.constants(), *known)};
            auto&      width{comp_.ctx().get_int(static_cast<u16>(bits), exact.is_negative())};
            const auto widened{TRY(coerce_to(value, width, src, {.what = use_site::kind::STORE}))};
            runtime = TRY(as_runtime(widened, src));
        }

        auto cast{cast_value(instruction_kind::BIT_CAST, runtime, target)};
        TRY(enum_cast_guard(cast, runtime, operand_ref, src));
        return cast;
    }
    case builtin_t::PTR_CAST: return cast_value(instruction_kind::PTR_CAST, runtime, target);
    case builtin_t::ALIGN_CAST:
        TRY(align_cast_guard(runtime, known, from, target, operand_src));
        return cast_value(instruction_kind::PTR_CAST, runtime, target);
    case builtin_t::PTR_FROM_INT:
        return cast_value(instruction_kind::PTR_FROM_INT, runtime, target);
    case builtin_t::INT_FROM_FLOAT:
        return gir::value{
            builder_.emit_cast(instruction_kind::WIDEN_CAST, runtime, target, runtime_safety()),
            target};
    case builtin_t::FLOAT_FROM_INT:
    case builtin_t::FLOAT_CAST: return cast_value(instruction_kind::WIDEN_CAST, runtime, target);
    case builtin_t::FROM_BACKING_INT: {
        auto&      backing{*comp_.ctx().backing_int_type(target, comp_.ptr_bits())};
        const auto coerced{TRY(coerce_to(value, backing, src, {.what = use_site::kind::STORE}))};
        const auto widened{TRY(as_runtime(coerced, src))};
        auto       cast{cast_value(instruction_kind::BIT_CAST, widened, target)};
        TRY(enum_cast_guard(cast, widened, operand_ref, src));
        return cast;
    }
    default: break;
    }

    UNREACHABLE("`apply_cast` lowers only the casts `builtin_cast` sends it");
}

auto analyzer::vector_cast(builtin_t      which,
                           const operand& value,
                           types::type&   target,
                           const source&  src,
                           const source&  operand_src) -> result<operand> {
    auto&       ctx{comp_.ctx()};
    auto&       pool{comp_.constants()};
    const auto& from{type_of(value)};
    const auto  name{syntax::builtin_name(which)};
    const auto  display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    const auto  to_vec{types::vector_of(target)};
    const auto  from_vec{types::vector_of(from)};
    if (!to_vec || !from_vec || to_vec->len != from_vec->len) {
        return comp_.report(u_,
                            operand_src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' converts a vector to a vector of as many lanes; "
                                        "found '{}' to '{}'",
                                        name,
                                        display(from),
                                        display(target)));
    }

    auto&      to{to_vec->underlying};
    auto&      lane{from_vec->underlying};
    const bool to_int{types::is_integer(to.get_kind())};
    const bool to_float{types::is_float(to.get_kind())};
    const bool from_int{types::is_integer(lane.get_kind())};
    const bool from_float{types::is_float(lane.get_kind())};
    const auto fits{[&] -> stdx::option<bool> {
        switch (which) {
        case builtin_t::INT_CAST: return to_int && from_int;
        case builtin_t::TRUNCATE:
            return to_int && from_int && domain_of(to).bits <= domain_of(lane).bits;
        case builtin_t::INT_FROM_BOOL:  return to_int && lane.get_kind() == types::type_kind::BOOL;
        case builtin_t::INT_FROM_FLOAT: return to_int && from_float;
        case builtin_t::FLOAT_FROM_INT: return to_float && from_int;
        case builtin_t::FLOAT_CAST:     return to_float && from_float;
        default:                        return stdx::none;
        }
    }()};
    if (!fits) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' doesn't convert vectors lane by lane", name));
    }
    if (!*fits) {
        return comp_.report(
            u_,
            operand_src,
            sema::error::TYPE_MISMATCH,
            fmt::format(
                "'{}' can't convert '{}' lanes to '{}' lanes", name, display(lane), display(to)));
    }

    // Lanes fold one at a time, a runtime body folding only the conversions `folds_whole` names
    const auto known{comptime_value(value)};
    const auto built{built_value(value)};
    const auto fold_lanes{[&](ip::index whole) -> result<operand> {
        if (pool.value_at(whole).data.is<ip::undefined_value>()) {
            return operand{pool.intern(ip::undefined_value{}, target)};
        }

        const auto agg{pool.value_at(whole).data.as_opt<ip::aggregate_value>()};
        ASSERT(agg, "a known vector that isn't undefined holds its lanes");
        const std::vector<stdx::option<ip::index>> lanes{agg->elements};
        std::vector<stdx::option<ip::index>>       out;
        for (const auto element : lanes) {
            // An undefined lane stays undefined
            if (!element) {
                out.emplace_back(stdx::none);
                continue;
            }
            const auto folded{TRY(fold_cast(which, *element, lane, to, src, operand_src))};
            const auto index{comptime_value(folded)};
            ASSERT(index, "a lane's cast folds, since its operand is known");
            out.emplace_back(*index);
        }

        return operand{pool.intern(ip::aggregate_value{std::move(out)}, target)};
    }};
    if (known && is_comptime()) { return fold_lanes(*known); }
    if (built && folds_whole(which, lane, to)) { return fold_lanes(*built); }

    TRY(require_runtime(src));
    const auto runtime{TRY(as_runtime(value, src))};
    switch (which) {
    case builtin_t::INT_CAST:
        // A known vector is checked lane by lane at compile time instead of guarded
        if (built) {
            DISCARD(TRY(fold_lanes(*built)));
        } else {
            TRY(int_cast_guard(runtime, target, operand_src));
        }

        return cast_value(instruction_kind::INT_CAST, runtime, target);
    case builtin_t::TRUNCATE:      return cast_value(instruction_kind::TRUNC_CAST, runtime, target);
    case builtin_t::INT_FROM_BOOL: return cast_value(instruction_kind::INT_CAST, runtime, target);
    case builtin_t::INT_FROM_FLOAT:
        return gir::value{
            builder_.emit_cast(instruction_kind::WIDEN_CAST, runtime, target, runtime_safety()),
            target};
    default: return cast_value(instruction_kind::WIDEN_CAST, runtime, target);
    }
}

auto analyzer::cast_operand(ref operand_ref, const source& src) -> result<operand> {
    auto       value{TRY(resolve_value(operand_ref, src))};
    const auto referenced{type_of(value).get_data().as_opt<types::reference>()};
    if (!referenced || comptime_value(value)) { return value; }

    // A cast reads what a reference operand refers to
    TRY(require_runtime(src));
    auto&      referent{referenced->underlying};
    const auto address{TRY(as_runtime(value, src))};
    return gir::value{builder_.emit_load(address, referent), referent};
}

auto analyzer::cast_value(instruction_kind kind, const gir::value& from, types::type& target)
    -> operand {
    return gir::value{builder_.emit_cast(kind, from, target), target};
}

auto analyzer::check_bit_cast(const types::type& from, const types::type& target, const source& src)
    -> result<void> {
    const auto display{[&](const types::type& t) { return comp_.ctx().type_display_name(t); }};
    if (types::is_comptime_numeric(target.get_kind())) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@bitCast` target '{}' has no bit layout; use `@as`", display(target)));
    }

    // A pointer's bits are an address, which only the pointer casts convert
    if (from.get_kind() == types::type_kind::POINTER ||
        target.get_kind() == types::type_kind::POINTER) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@bitCast` cannot convert the pointer '{}'; use "
                        "`@intFromPtr`, `@ptrFromInt` or `@ptrCast`",
                        display(from.get_kind() == types::type_kind::POINTER ? from : target)));
    }

    // A `bool` is one bit stored in a byte, which only the bool casts convert
    const auto holds_bool{[](const types::type& t) {
        gsl::not_null<const types::type*> element{&t};
        while (const auto arr{element->get_data().as_opt<types::array>()}) {
            element = &arr->underlying;
        }
        return element->get_kind() == types::type_kind::BOOL;
    }};
    if (from.get_kind() == types::type_kind::BOOL || holds_bool(target)) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            "`@bitCast` cannot convert a `bool`; use `@intFromBool` or `@boolFromInt`");
    }

    // An untyped float has the bit pattern of an `f64`, an untyped integer takes the target's
    const auto& source_type{from.get_kind() == types::type_kind::COMPTIME_FLOAT
                                ? builtin(types::type_kind::F64)
                                : from};
    const bool  untyped_int{from.get_kind() == types::type_kind::COMPTIME_INT};
    if (untyped_int && bit_width(target)) { return {}; }

    // An aggregate only has a bit pattern to reinterpret when it is bit-packed
    const auto is_aggregate{[](const types::type& t) {
        return t.get_kind() == types::type_kind::STRUCT || t.get_kind() == types::type_kind::UNION;
    }};
    if (!types::is_vector(source_type) && !types::is_vector(target) &&
        (is_aggregate(source_type) || is_aggregate(target))) {
        const auto from_bits{bit_width(source_type)};
        const auto to_bits{bit_width(target)};
        if (!from_bits || !to_bits) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("`@bitCast` needs types with a defined bit layout; "
                            "'{}' is not a packed struct or union",
                            display(from_bits || untyped_int ? target : source_type)));
        }

        if (*from_bits != *to_bits) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("`@bitCast` requires equally sized types; '{}' is {} "
                                            "bit(s) but '{}' is {} bit(s)",
                                            display(source_type),
                                            *from_bits,
                                            display(target),
                                            *to_bits));
        }

        return {};
    }

    const auto from_bits{bit_width(source_type)};
    const auto to_bits{bit_width(target)};
    if (!from_bits || !to_bits) {
        const auto& layoutless{from_bits || untyped_int ? target : source_type};
        const bool  is_enum{layoutless.get_kind() == types::type_kind::ENUM};
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("`@bitCast` needs types with a defined bit layout; '{}' "
                                        "has none{}",
                                        display(layoutless),
                                        is_enum ? "; use `@backingInt` or `@fromBackingInt`" : ""));
    }

    // Widths are compared in bits, since an `f80` and a `u80` may be padded apart
    if (*from_bits != *to_bits) {
        const bool bytes{*from_bits % 8 == 0 && *to_bits % 8 == 0};
        const auto unit{bytes ? "byte(s)" : "bit(s)"};
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@bitCast` requires equally sized types; '{}' is {} {} but '{}' is {} {}",
                        display(source_type),
                        bytes ? *from_bits / 8 : *from_bits,
                        unit,
                        display(target),
                        bytes ? *to_bits / 8 : *to_bits,
                        unit));
    }

    return {};
}

auto analyzer::bit_width(const types::type& t) const -> stdx::option<u64> {
    if (const auto arr{t.get_data().as_opt<types::array>()}) {
        // Elements lie end to end only when each fills its storage exactly
        const auto elem{bit_width(arr->underlying)};
        const auto layout{comp_.ctx().target_info.layout};
        const auto len{arr->len.known()};
        if (!elem || !len || arr->null_terminated ||
            *elem != gir::size_of(arr->underlying, layout) * 8) {
            return stdx::none;
        }

        return *elem * *len;
    }

    // A bit-packed aggregate is its backing integer
    const auto ptr_bits{comp_.ptr_bits()};
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) {
        if (!st->is_bit_packed()) { return stdx::none; }
        return types::packed_backing_bits(*st, ptr_bits).transform([](u32 b) { return u64{b}; });
    }

    if (const auto ut{t.get_data().as_opt<types::union_t>()}) {
        if (!ut->is_bit_packed()) { return stdx::none; }
        return types::packed_union_backing_bits(*ut, ptr_bits).transform([](u32 b) {
            return u64{b};
        });
    }

    // A vector's lanes lie end to end, a `bool` lane taking one bit
    if (const auto vec{types::vector_of(t)}) {
        const auto lane{vec->underlying.get_kind() == types::type_kind::BOOL
                            ? stdx::option<u64>{1}
                            : bit_width(vec->underlying)};
        const auto len{vec->len.known()};
        if (!lane || !len) { return stdx::none; }
        return *lane * *len;
    }

    if (!has_fixed_bit_layout(t)) { return stdx::none; }
    if (const auto format{types::float_format_of(t)}) { return format_info(*format).storage_bits; }
    if (t.get_kind() == types::type_kind::BOOL) { return u64{8}; }
    if (t.get_kind() == types::type_kind::POINTER) { return u64{comp_.ptr_bits()}; }
    return u64{domain_of(t).bits};
}

auto analyzer::lane_offset(usize i, usize len, u64 width) const -> u64 {
    // Lane zero is lowest on a little-endian target, and highest on a big-endian one
    const auto facts{comp_.ctx().target_info.facts};
    return (facts.endian == "little" ? i : len - 1 - i) * width;
}

auto analyzer::bits_of(ip::index value, const types::type& type, const source& src)
    -> result<big_int> {
    const auto& pool{comp_.constants()};
    const auto  data{pool.value_at(value).data};

    // A bit-packed aggregate's bits are its fields' at their offsets, a union's at offset zero
    const auto ptr_bits{comp_.ptr_bits()};
    const auto field_bits{[&](ip::index field, const types::type& field_type) -> result<big_int> {
        const auto width{types::packed_field_bits(field_type, ptr_bits)};
        const auto bits{TRY(bits_of(field, field_type, src))};
        return width ? bit_pattern(bits, *width) : bits;
    }};
    if (const auto st{type.get_data().as_opt<types::struct_t>()}; st && st->is_bit_packed()) {
        const auto agg{data.as_opt<ip::aggregate_value>()};
        ASSERT(agg, "a known packed struct holds its fields");
        big_int out{};
        for (usize i{0}; i < agg->elements.size(); ++i) {
            if (!agg->elements[i]) { continue; }
            out = out | TRY(field_bits(*agg->elements[i], st->type_at(i)))
                            .shl(types::packed_field_offset(*st, i, ptr_bits));
        }
        return out;
    }

    if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && ut->is_bit_packed()) {
        const auto un{data.as_opt<ip::union_value>()};
        ASSERT(un && !un->payload.empty(), "a known packed union holds its active field");

        const auto field{std::ranges::find(ut->field_names, un->active_field)};
        const auto index{static_cast<usize>(field - ut->field_names.begin())};
        return field_bits(un->payload.front(), ut->type_at(index));
    }

    if (const auto vec{types::vector_of(type)}) {
        const auto& lane{vec->underlying};
        const auto  width{lane.get_kind() == types::type_kind::BOOL ? u64{1} : *bit_width(lane)};
        const auto  agg{data.as_opt<ip::aggregate_value>()};
        big_int     out{};
        const auto  len{TRY(known_length(vec->len))};
        for (usize i{0}; i < len; ++i) {
            if (!agg || i >= agg->elements.size() || !agg->elements[i]) {
                return comp_.report(u_,
                                    src,
                                    sema::error::COMPTIME_EVALUATION_FAILED,
                                    "`@bitCast` of an undefined lane at compile time");
            }

            const auto bits{bit_pattern(TRY(bits_of(*agg->elements[i], lane, src)), width)};
            out = out | bits.shl(lane_offset(i, len, width));
        }
        return out;
    }

    // An array is stored element after element, so it reads like a vector of them
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        const auto width{*bit_width(arr->underlying)};
        const auto len{TRY(known_length(arr->len))};
        const auto agg{data.as_opt<ip::aggregate_value>()};
        const auto text{data.as_opt<std::string>()};
        big_int    out{};
        for (usize i{0}; i < len; ++i) {
            big_int element{};
            if (agg && i < agg->elements.size() && agg->elements[i]) {
                element = TRY(bits_of(*agg->elements[i], arr->underlying, src));
            } else if (text && i < text->size()) {
                element = big_int{u128{static_cast<u8>((*text)[i])}};
            } else {
                return comp_.report(u_,
                                    src,
                                    sema::error::COMPTIME_EVALUATION_FAILED,
                                    "`@bitCast` of an undefined element at compile time");
            }
            out = out | bit_pattern(element, width).shl(lane_offset(i, len, width));
        }
        return out;
    }

    if (const auto b{data.as_opt<bool>()}) { return big_int{u128{*b ? 1U : 0U}}; }
    if (const auto number{data.as_opt<f128>()}) {
        return big_int{number->encode(*types::float_format_of(type))};
    }

    if (const auto exact{int_of(pool, value)}) { return bit_pattern(*exact, domain_of(type).bits); }

    // An enum field is its backing integer, a `void` one no bits at all
    if (const auto e{data.as_opt<ip::enum_value>()}) {
        const auto backing{comp_.ctx().backing_int_type(type, comp_.ptr_bits())};
        return bit_pattern(e->value, backing ? domain_of(*backing).bits : 64);
    }
    if (data.is<ip::void_value>()) { return big_int{}; }
    if (data.is<ip::undefined_value>()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "`@bitCast` of an undefined value at compile time");
    }

    // A pointer field holding an address has no number until the program runs
    ASSERT(data.is<ip::address_value>() || data.is<ip::memory_value>(),
           "a known value with a bit layout is a number, a bool, an enum or an address");
    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        "an address has no bit pattern at compile time");
}

auto analyzer::check_field_bits(const big_int&   bits,
                                types::type&     type,
                                std::string_view name,
                                const source&    src) -> result<void> {
    // A reference is never null, and an exhaustive enum holds one of its variants
    if (type.get_kind() == types::type_kind::REFERENCE && bits.is_zero()) {
        return comp_.report(
            u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            fmt::format("field '{}' is a reference, which these bits leave null", name));
    }

    const auto en{type.get_data().as_opt<types::enum_t>()};
    const auto n{en && !en->non_exhaustive ? comp_.nominal_of(type) : stdx::none};
    if (!n) { return {}; }
    const auto domain{domain_of(en->underlying)};
    const auto held{wrap_int(bits, domain.bits, domain.is_signed)};
    if (std::ranges::contains(n->enum_values, held)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        fmt::format("field '{}' would hold {}, which is no variant of '{}'",
                                    name,
                                    held.to_string(),
                                    comp_.ctx().type_display_name(type)));
}

auto analyzer::value_of_bits(const big_int& bits, types::type& type, const source& src)
    -> result<ip::index> {
    auto&      pool{comp_.constants()};
    const auto extract{[](const big_int& from, u64 offset, u64 width) {
        return bit_pattern(from.shr(offset), width);
    }};
    if (const auto vec{types::vector_of(type)}) {
        auto&      lane{vec->underlying};
        const auto width{lane.get_kind() == types::type_kind::BOOL ? u64{1} : *bit_width(lane)};
        std::vector<stdx::option<ip::index>> lanes;
        const auto                           len{TRY(known_length(vec->len))};
        for (usize i{0}; i < len; ++i) {
            const auto at{extract(bits, lane_offset(i, len, width), width)};
            lanes.emplace_back(TRY(value_of_bits(at, lane, src)));
        }
        return pool.intern(ip::aggregate_value{std::move(lanes)}, type);
    }

    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        const auto                           width{*bit_width(arr->underlying)};
        const auto                           len{TRY(known_length(arr->len))};
        std::vector<stdx::option<ip::index>> elements;
        for (usize i{0}; i < len; ++i) {
            const auto at{extract(bits, lane_offset(i, len, width), width)};
            elements.emplace_back(TRY(value_of_bits(at, arr->underlying, src)));
        }
        return pool.intern(ip::aggregate_value{std::move(elements)}, type);
    }

    // A packed struct's fields are read from their offsets
    const auto ptr_bits{comp_.ptr_bits()};
    const auto field_width{[&](const types::type& field_type) {
        return types::packed_field_bits(field_type, ptr_bits).value_or(0);
    }};
    if (const auto st{type.get_data().as_opt<types::struct_t>()}; st && st->is_bit_packed()) {
        std::vector<stdx::option<ip::index>> fields;
        for (usize i{0}; i < st->fields.size(); ++i) {
            auto&      field_type{st->type_at(i)};
            const auto at{extract(
                bits, types::packed_field_offset(*st, i, ptr_bits), field_width(field_type))};
            TRY(check_field_bits(at, field_type, st->field_names[i], src));
            fields.emplace_back(TRY(value_of_bits(at, field_type, src)));
        }
        return pool.intern(ip::aggregate_value{std::move(fields)}, type);
    }

    // A packed union's bits are its first field's, which any other field reads too
    if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && ut->is_bit_packed()) {
        auto&      field_type{ut->type_at(0)};
        const auto payload{
            TRY(value_of_bits(extract(bits, 0, field_width(field_type)), field_type, src))};
        return pool.intern(ip::union_value{.active_field = std::string{ut->field_names.front()},
                                           .payload      = {payload}},
                           type);
    }

    // An enum is the value its backing integer holds
    if (type.get_kind() == types::type_kind::ENUM) {
        if (const auto backing{comp_.ctx().backing_int_type(type, ptr_bits)}) {
            const auto domain{domain_of(*backing)};
            return intern_int(pool, wrap_int(bits, domain.bits, domain.is_signed), type);
        }
    }

    // A pointer field's bits are its address, as `@ptrFromInt` makes it
    if (type.get_kind() == types::type_kind::POINTER ||
        type.get_kind() == types::type_kind::REFERENCE) {
        return pool.intern(static_cast<u64>(*bit_pattern(bits, 64).to_u128()), type);
    }

    if (type.get_kind() == types::type_kind::BOOL) { return pool.intern(!bits.is_zero(), type); }
    if (const auto format{types::float_format_of(type)}) {
        const auto encoded{*bit_pattern(bits, 128).to_u128()};
        return gir::value::constant(pool, f128::decode(encoded, *format), type).constant_index();
    }

    if (types::is_integer(type.get_kind())) {
        const auto domain{domain_of(type)};
        return intern_int(pool, wrap_int(bits, domain.bits, domain.is_signed), type);
    }

    // A field with no bits holds the one value it can
    ASSERT(type.get_kind() == types::type_kind::VOID_,
           "every type with a bit layout is read above");
    return pool.intern(ip::void_value{}, type);
}

auto analyzer::fold_cast(builtin_t          which,
                         ip::index          index,
                         const types::type& from,
                         types::type&       target,
                         const source&      src,
                         const source&      operand_src) -> result<operand> {
    auto&       pool{comp_.constants()};
    auto&       ctx{comp_.ctx()};
    const auto& v{pool.value_at(index)};
    const auto  exact{int_of(v)};
    const auto  number{v.data.as_opt<f128>()};
    const auto  display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    const auto  fits{[&](const big_int& value) {
        return target.get_kind() == types::type_kind::COMPTIME_INT ||
               types::comptime_int_fits(value, target, comp_.ptr_bits());
    }};

    const auto format_of{[&](const types::type& t) {
        return t.get_kind() == types::type_kind::COMPTIME_FLOAT ? float_format::QUAD
                                                                : *types::float_format_of(t);
    }};

    // An undefined value converts to an undefined one
    if (v.data.is<ip::undefined_value>()) { return pool.intern(ip::undefined_value{}, target); }

    switch (which) {
    case builtin_t::INT_CAST:
        if (!fits(*exact)) {
            return comp_.report(
                u_,
                operand_src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("Integer value {} is out of range for target type '{}' in @intCast",
                            exact->to_string(),
                            display(target)));
        }
        return intern_int(pool, *exact, target);
    case builtin_t::TRUNCATE: {
        const auto domain{domain_of(target)};
        return intern_int(pool, wrap_int(*exact, domain.bits, domain.is_signed), target);
    }
    case builtin_t::INT_FROM_BOOL: {
        const bool b{*v.data.as_opt<bool>()};
        return intern_int(pool, big_int{static_cast<u128>(b ? 1 : 0)}, target);
    }
    case builtin_t::FROM_BACKING_INT: {
        // A packed struct or union is its backing integer's bits
        if (target.get_kind() != types::type_kind::ENUM) {
            ASSERT(exact, "`apply_cast` checks the operand is an integer of the backing width");
            return TRY(value_of_bits(bit_pattern(*exact, *bit_width(target)), target, src));
        }

        const auto n{comp_.nominal_of(target)};
        ASSERT(n && exact, "Sema declares every enum it reaches, and the operand is an integer");
        const bool  variant{std::ranges::contains(n->enum_values, *exact)};
        const auto& en{target.get_data().as<types::enum_t>()};
        if (!variant && !en.non_exhaustive) {
            return comp_.report(
                u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("{} is not a value of enum '{}'", exact->to_string(), display(target)));
        }

        return intern_int(pool, *exact, target);
    }
    case builtin_t::BIT_CAST: {
        // An array or vector reinterprets its elements' bits end to end, a packed type its fields'
        // A speculated fold leaves reinterpreting a vector's bits to runtime
        if (comp_.speculating() && (types::is_vector(from) || types::is_vector(target))) {
            return comp_.needs_runtime(u_, src);
        }

        // An integer keeps its pattern at any width
        if (exact && from.get_kind() == types::type_kind::COMPTIME_INT &&
            types::is_integer(target.get_kind())) {
            const auto domain{domain_of(target)};
            return intern_int(pool, wrap_int(*exact, domain.bits, domain.is_signed), target);
        }

        // An untyped integer takes the target's width, an untyped float an `f64`'s pattern
        const auto width{bit_width(target)};
        ASSERT(width, "`check_bit_cast` leaves only targets with a bit layout");
        if (exact && from.get_kind() == types::type_kind::COMPTIME_INT) {
            if (!exact->fits(*width, false) && !exact->fits(*width, true)) {
                return comp_.report(u_,
                                    src,
                                    sema::error::LITERAL_OUT_OF_RANGE,
                                    fmt::format("{} has more bits than '{}' holds",
                                                exact->to_string(),
                                                display(target)));
            }
            return operand{TRY(value_of_bits(bit_pattern(*exact, *width), target, src))};
        }
        if (number && from.get_kind() == types::type_kind::COMPTIME_FLOAT) {
            const big_int pattern{number->encode(format_of(builtin(types::type_kind::F64)))};
            return operand{TRY(value_of_bits(pattern, target, src))};
        }
        const auto pattern{TRY(bits_of(index, from, src))};
        return operand{TRY(value_of_bits(pattern, target, src))};
    }
    case builtin_t::INT_FROM_FLOAT: {
        ASSERT(number, "`apply_cast` checks the operand is a float");
        const auto truncated{number->trunc()};
        const auto whole{truncated.is_negative()
                             ? truncated.to_int().transform([](i128 v) { return big_int{v}; })
                             : truncated.to_uint().transform([](u128 v) { return big_int{v}; })};
        if (!whole || number->is_nan() || !fits(*whole)) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                fmt::format("Float value {} is out of range for target type '{}' "
                                            "in @intFromFloat",
                                            number->to_string(),
                                            display(target)));
        }

        return intern_int(pool, *whole, target);
    }
    case builtin_t::FLOAT_FROM_INT: {
        ASSERT(exact, "`apply_cast` checks the operand is an integer");
        return gir::value::constant(pool, float_of_int(*exact, format_of(target)), target)
            .constant_index();
    }
    case builtin_t::FLOAT_CAST: {
        if (exact) {
            return gir::value::constant(pool, float_of_int(*exact, format_of(target)), target)
                .constant_index();
        }

        // A value past the target's range rounds to infinity
        return gir::value::constant(pool, number->round_to(format_of(target)), target)
            .constant_index();
    }
    case builtin_t::PTR_FROM_INT: {
        // A pointer known at compile time is its address as an integer, a negative one wrapping
        const auto address{exact ? wrap_int(*exact, comp_.ptr_bits(), false).to_u128()
                                 : stdx::none};
        ASSERT(address && *address <= std::numeric_limits<u64>::max(),
               "an integer wrapped to the pointer width fits 64 bits");

        return pool.intern(static_cast<u64>(*address), target);
    }
    case builtin_t::ALIGN_CAST:
        TRY(align_cast_guard(stdx::none, index, from, target, operand_src));
        if (const auto address{v.data.as_opt<u64>()}) { return pool.intern(*address, target); }
        [[fallthrough]];
    case builtin_t::PTR_CAST: {
        // A known address keeps what it points at under its new type
        if (const auto address{v.data.as_opt<ip::address_value>()}) {
            return pool.intern(TRY(addresses{*this}.recast_address(*address, target, src)), target);
        }

        if (v.data.is<ip::nullptr_value>()) { return pool.intern(ip::nullptr_value{}, target); }
        break;
    }
    default: break;
    }

    // Speculating, the cast only means the value is computed at runtime
    if (comp_.speculating()) { return comp_.needs_runtime(u_, src); }

    // An address of compile-time memory keeps the memory under its new type
    if (const auto memory{v.data.as_opt<ip::memory_value>()}) {
        return recast_memory(*memory, target, src);
    }
    return comp_.needs_runtime(u_, src);
}

auto analyzer::unary_cast(inst_id inst, builtin_t which, ref operand_ref) -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  value{TRY(which == builtin_t::BOOL_FROM_INT ? cast_operand(operand_ref, src)
                                                            : resolve_value(operand_ref, src))};
    auto&       from{type_of(value)};
    if (from.is_poison()) { return stdx::err{stop::POISON}; }
    auto&      ctx{comp_.ctx()};
    auto&      pool{comp_.constants()};
    const auto display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    const auto mismatch{[&](std::string message) -> stdx::err<stop> {
        return comp_.report(u_,
                            cast_operand_src(inst, operand_ref),
                            sema::error::TYPE_MISMATCH,
                            std::move(message));
    }};
    const auto known{comptime_value(value)};
    if (known && pool.is_type(*known)) {
        return comp_.report(u_,
                            cast_operand_src(inst, operand_ref),
                            sema::error::TYPE_USED_AS_VALUE,
                            fmt::format("`{}` expects a value to convert, but was given a type",
                                        syntax::builtin_name(which)));
    }

    switch (which) {
    case builtin_t::BOOL_FROM_INT: {
        auto& bool_type{builtin(types::type_kind::BOOL)};

        // Each lane of an integer vector is whether that one is non-zero
        if (const auto vec{types::vector_of(from)}) {
            if (!types::is_integer(vec->underlying.get_kind())) {
                return mismatch(
                    fmt::format("'@boolFromInt' expects integer lanes; found '{}'", display(from)));
            }

            auto& result_type{ctx.with_lane(from, bool_type)};
            if (const auto lanes{vectors{*this}.lanes_of(value, vec->len)};
                lanes && is_comptime()) {
                std::vector<stdx::option<ip::index>> out;
                for (const auto lane : *lanes) {
                    const auto exact{int_of(pool, lane)};
                    ASSERT(exact, "'@boolFromInt' checks its lanes are integers");
                    out.emplace_back(pool.intern(!(*exact == big_int{u128{0}}), bool_type));
                }

                return operand{pool.intern(ip::aggregate_value{std::move(out)}, result_type)};
            }

            TRY(require_runtime(src));
            const auto zero{pool.intern(ip::zero_value{}, from)};
            const auto operand_value{TRY(as_runtime(value, src))};
            return gir::value{
                builder_.emit_binary(
                    instruction_kind::NE, operand_value, constant(zero, from), result_type),
                result_type};
        }

        if (!is_int_like(from) && from.get_kind() != types::type_kind::POINTER) {
            return mismatch(fmt::format(
                "`@boolFromInt` operand must be an integer or pointer; found '{}'", display(from)));
        }

        // A runtime body compares even a known operand
        if (known && is_comptime()) {
            const auto& v{pool.value_at(*known)};
            if (const auto exact{int_of(v)}) {
                return pool.intern(!(*exact == big_int{u128{0}}), bool_type);
            }

            if (v.data.is<ip::nullptr_value>()) { return pool.intern(false, bool_type); }

            // A known address names a declaration or comptime memory, so it is never null
            if (v.data.is<ip::address_value>() || v.data.is<ip::memory_value>() ||
                v.data.is<ip::dyn_value>()) {
                return pool.intern(true, bool_type);
            }
            UNREACHABLE("a known pointer is an integer, `nullptr`, an address or a `dyn`");
        }

        TRY(require_runtime(src));
        const auto operand{TRY(as_runtime(value, src))};
        const auto zero{
            from.get_kind() == types::type_kind::POINTER
                ? constant(pool.intern(ip::nullptr_value{}, builtin(types::type_kind::NULLPTR)),
                           builtin(types::type_kind::NULLPTR))
                : constant(pool.intern(u64{0}, from), from)};
        return gir::value{builder_.emit_binary(instruction_kind::NE, operand, zero, bool_type),
                          bool_type};
    }
    case builtin_t::INT_FROM_PTR: {
        if (from.get_kind() != types::type_kind::POINTER && !is_code_pointer(from)) {
            return mismatch(fmt::format("'@intFromPtr' operand must be a pointer; found '{}'{}",
                                        display(from),
                                        from.get_kind() == types::type_kind::REFERENCE
                                            ? " (did you mean `^` instead of `&`?)"
                                            : ""));
        }

        // A known address has no number at compile time
        if (known) {
            // An address made from an integer is that integer, read at runtime in a function
            if (const auto number{int_of(pool, *known)}) {
                if (!is_comptime()) {
                    return cast_value(instruction_kind::INT_FROM_PTR,
                                      constant(*known, from),
                                      builtin(types::type_kind::USIZE));
                }

                return operand{intern_int(pool, *number, builtin(types::type_kind::USIZE))};
            }

            // Heap memory's number is its block and offset, for compile-time code to compare
            if (const auto memory{known_as<ip::memory_value>(pool, *known)};
                memory && is_comptime() && !comp_.speculating()) {
                if (const auto address{heap_bytes{*this}.heap_address(*memory)}) {
                    comp_.note_differs_at_runtime();
                    return operand{pool.intern(*address, builtin(types::type_kind::USIZE))};
                }
            }

            // A runtime body reads the address where the value is stored
            if (is_comptime()) { return comp_.needs_runtime(u_, src); }
            return cast_value(instruction_kind::INT_FROM_PTR,
                              TRY(as_runtime(value, src)),
                              builtin(types::type_kind::USIZE));
        }

        TRY(require_runtime(src));
        return cast_value(instruction_kind::INT_FROM_PTR,
                          TRY(as_runtime(value, src)),
                          builtin(types::type_kind::USIZE));
    }
    case builtin_t::BACKING_INT: {
        const auto backing{ctx.backing_int_type(from, comp_.ptr_bits())};
        if (!backing) {
            return mismatch(fmt::format("`@backingInt` operand must be an enum, a packed "
                                        "struct or union, or a tagged union; found '{}'",
                                        display(from)));
        }

        // An operand a runtime body could evaluate at compile time folds too
        const auto folded{known || is_comptime() ? known : speculated_operand(operand_ref, src)};
        if (folded) {
            const auto& v{pool.value_at(*folded)};
            if (v.data.is<ip::undefined_value>()) {
                if (comp_.checking_bounds()) {
                    return pool.intern(ip::undefined_value{}, *backing);
                }
                return comp_.report(u_,
                                    src,
                                    sema::error::COMPTIME_EVALUATION_FAILED,
                                    "`@backingInt` can't read an undefined value at compile time");
            }
            if (const auto exact{int_of(v)}; exact && from.get_kind() == types::type_kind::ENUM) {
                return intern_int(pool, *exact, *backing);
            }

            // A tagged union's backing integer is its tag, while a packed one's is its bits
            const auto u{v.data.as_opt<ip::union_value>()};
            const auto ut{from.get_data().as_opt<types::union_t>()};
            if (u && ut && !ut->is_bit_packed()) {
                const auto at{std::ranges::find(ut->field_names, u->active_field)};
                const auto tag{static_cast<u128>(at - ut->field_names.begin())};
                return intern_int(pool, big_int{tag}, *backing);
            }

            // A bit-packed value's backing integer is its bits
            if (is_bit_packed(from)) {
                const auto bits{TRY(bits_of(*folded, from, src))};
                const auto domain{domain_of(*backing)};
                return intern_int(pool, wrap_int(bits, domain.bits, domain.is_signed), *backing);
            }

            UNREACHABLE("`@backingInt` takes only an enum, a tagged union or a packed value");
        }

        TRY(require_runtime(src));

        // A tagged union's backing integer is its tag, read where the union lies
        if (from.get_kind() == types::type_kind::UNION && !is_bit_packed(from)) {
            const auto base{TRY(address_of(operand_ref, src))};
            return gir::value{builder_.emit_union_tag(base.address, *backing), *backing};
        }

        return cast_value(instruction_kind::BIT_CAST, TRY(as_runtime(value, src)), *backing);
    }
    case builtin_t::CONST_CAST:
    case builtin_t::VOLATILE_CAST: {
        const auto kind{from.get_kind()};
        const bool castable{kind == types::type_kind::POINTER ||
                            kind == types::type_kind::REFERENCE ||
                            kind == types::type_kind::SLICE || kind == types::type_kind::ARRAY};
        if (which == builtin_t::CONST_CAST && !castable) {
            return mismatch(fmt::format(
                "Expected pointer, reference, slice, or array type; found '{}'", display(from)));
        }

        auto& target{which == builtin_t::CONST_CAST ? *ctx.pool.with_const(from, false)
                                                    : *ctx.pool.strip_volatile(from)};
        // A known value keeps what it holds under the qualified type
        if (known && is_comptime()) {
            ip::value_data data{pool.value_at(*known).data};
            return operand{pool.intern(std::move(data), target)};
        }

        TRY(require_runtime(src));

        // An array is retyped where it lies, so writes through the result reach it
        if (kind == types::type_kind::ARRAY) {
            const auto base{TRY(address_of(operand_ref, src))};
            return slot_value{.address    = gir::value{base.address.data, target},
                              .type       = &target,
                              .is_mutable = which == builtin_t::CONST_CAST};
        }

        return gir::value{TRY(as_runtime(value, src)).data, target};
    }
    default: break;
    }

    UNREACHABLE("`builtin_cast` sends `unary_cast` only the casts it handles");
}

auto analyzer::slice_from_ptr(inst_id inst, ref ptr_ref, ref len_ref) -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  ptr{TRY(resolve_value(ptr_ref, src))};
    auto&       ptr_type{type_of(ptr)};
    if (ptr_type.is_poison()) { return stdx::err{stop::POISON}; }
    const auto data{ptr_type.get_data().as_opt<types::pointer>()};
    if (!data) {
        return comp_.report(u_,
                            cast_operand_src(inst, ptr_ref),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("Expected a pointer-yielding expression; found '{}'",
                                        comp_.ctx().type_display_name(ptr_type)));
    }

    // The slice keeps the pointer's mutability, and no sentinel since the pointer promises none
    auto&      ctx{comp_.ctx()};
    const auto mut{ptr_type.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE};
    auto&      slice_type{ctx.get_slice(mut, false, data->underlying)};
    auto&      usize_type{builtin(types::type_kind::USIZE)};
    const auto len{TRY(resolve_value(len_ref, src))};
    // Speculating, the slice only means the value is computed at runtime
    if (const auto known{comptime_value(ptr)}; known && is_comptime() && !comp_.speculating()) {
        const auto count{TRY(coerce_to(len, usize_type, src, {.what = use_site::kind::STORE}))};
        const auto exact{TRY(require_comptime_int(count, src)).to_u128()};
        ASSERT(exact && *exact <= std::numeric_limits<u64>::max(), "a 'usize' fits 64 bits");
        return operand{TRY(slice_from(*known, static_cast<u64>(*exact), slice_type, src))};
    }

    TRY(require_runtime(src));
    const auto ptr_value{TRY(as_runtime(ptr, src))};
    // A slice's data pointer is never null, even when it holds nothing
    TRY(check_not_null(gir::value{ptr_value.data, ptr_type}, src));
    const auto len_usize{TRY(coerce_to(len, usize_type, src, {.what = use_site::kind::STORE}))};
    const auto len_value{TRY(as_runtime(len_usize, src))};
    return assemble_slice(gir::value{ptr_value.data, ptr_type}, len_value, slice_type);
}

auto analyzer::int_cast_guard(const gir::value& value, const types::type& target, const source& src)
    -> result<void> {
    const auto& to_lane{types::lane_type_of(target)};
    if (!runtime_safety() || !types::is_integer(to_lane.get_kind()) || !value.type) { return {}; }

    // A vector's lanes are each compared against splat bounds, and must all be in range
    auto&      from_type{*value.type};
    const bool is_vector{types::is_vector(from_type)};
    auto&      from_lane{types::lane_type_of(from_type)};
    const auto from{domain_of(from_lane)};
    const auto to{domain_of(to_lane)};
    auto&      pool{comp_.constants()};
    auto&      scalar_bool{builtin(types::type_kind::BOOL)};
    auto&      bool_type{is_vector ? comp_.ctx().with_lane(from_type, scalar_bool) : scalar_bool};
    const auto bound{[&](const big_int& exact) {
        auto scalar{constant(intern_int(pool, exact, from_lane), from_lane)};
        if (!is_vector) { return scalar; }
        return gir::value{builder_.emit_vector_op(instruction_kind::SPLAT, {scalar}, from_type),
                          from_type};
    }};

    // The target's smallest or largest value
    const auto limit{[&](bool upper) {
        const big_int one{u128{1}};
        const auto    span{one.shl(to.is_signed ? to.bits - 1U : to.bits)};
        const auto    exact{upper ? span - one : to.is_signed ? -span : big_int{u128{0}}};
        return bound(exact);
    }};
    const auto compare{[&](instruction_kind kind, const gir::value& bound) {
        return gir::value{builder_.emit_binary(kind, value, bound, bool_type), bool_type};
    }};
    const auto both{[&](const gir::value& a, const gir::value& b) {
        return gir::value{builder_.emit_binary(instruction_kind::AND, a, b, bool_type), bool_type};
    }};

    stdx::option<gir::value> ok;
    if (from.is_signed && to.is_signed) {
        if (from.bits > to.bits) {
            const auto lo{limit(false)};
            const auto hi{limit(true)};
            const auto ge{compare(instruction_kind::GE, lo)};
            ok.emplace(both(ge, compare(instruction_kind::LE, hi)));
        }
    } else if (!from.is_signed && !to.is_signed) {
        if (from.bits > to.bits) { ok.emplace(compare(instruction_kind::LE, limit(true))); }
    } else if (from.is_signed) {
        const auto zero{bound(big_int{u128{0}})};
        const auto non_negative{compare(instruction_kind::GE, zero)};
        if (from.bits > to.bits) {
            ok.emplace(both(non_negative, compare(instruction_kind::LE, limit(true))));
        } else {
            ok.emplace(non_negative);
        }
    } else if (from.bits >= to.bits) {
        ok.emplace(compare(instruction_kind::LE, limit(true)));
    }

    if (!ok) { return {}; }
    if (is_vector) {
        ok.emplace(builder_.emit_vector_op(instruction_kind::REDUCE,
                                           {*ok},
                                           scalar_bool,
                                           std::to_underlying(gir::reduce_op::AND)),
                   scalar_bool);
    }

    return guard(*ok, gir::checks::INT_OUT_OF_RANGE, src);
}

auto analyzer::align_cast_guard(stdx::option<gir::value> ptr,
                                stdx::option<ip::index>  known,
                                const types::type&       from,
                                const types::type&       target,
                                const source&            src) -> result<void> {
    // Only an alignment past the operand's own can fail
    const auto& want{target.get_data().as<types::pointer>()};
    const auto& have{from.get_data().as<types::pointer>()};
    const auto  alignment{TRY(effective_alignment(want.underlying, want.alignment, src))};
    if (alignment <= TRY(effective_alignment(have.underlying, have.alignment, src))) { return {}; }

    // An address made from an integer is checked here, any other only once it runs
    if (const auto address{known ? known_as<u64>(comp_.constants(), *known) : stdx::none}) {
        if (*address % types::to_bytes(alignment) == 0) { return {}; }
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("'@alignCast' of address {:#x}, which is not {}-byte "
                                        "aligned for '{}'",
                                        *address,
                                        alignment,
                                        comp_.ctx().type_display_name(target)));
    }
    if (!ptr || !runtime_safety()) { return {}; }

    auto&      usize_type{builtin(types::type_kind::USIZE)};
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto address{gir::value{
        builder_.emit_cast(instruction_kind::INT_FROM_PTR, *ptr, usize_type), usize_type}};
    const auto low{gir::value{builder_.emit_binary(instruction_kind::AND,
                                                   address,
                                                   usize_constant(types::to_bytes(alignment) - 1),
                                                   usize_type),
                              usize_type}};
    const auto ok{gir::value{
        builder_.emit_binary(instruction_kind::EQ, low, usize_constant(0), bool_type), bool_type}};
    return guard(ok, gir::checks::INCORRECT_ALIGNMENT, src);
}

auto analyzer::enum_cast_guard(const operand&    cast,
                               const gir::value& from,
                               ref               operand_ref,
                               const source&     src) -> result<void> {
    const auto value{cast.as_opt<gir::value>()};
    if (!runtime_safety() || !value || !from.type) { return {}; }

    // A packed struct made of raw bits has each field checked as its own type
    if (const auto st{value->type->get_data().as_opt<types::struct_t>()};
        st && st->is_bit_packed()) {
        auto& type{*value->type};
        return packed_fields_guard(spill(*value, type, false), src);
    }

    if (!types::is_integer(from.type->get_kind())) { return {}; }
    const auto en{value->type->get_data().as_opt<types::enum_t>()};
    const auto n{comp_.nominal_of(*value->type)};
    if (!en || en->non_exhaustive || !n || n->enum_values.empty()) { return {}; }

    // A value known at compile time to land on a variant needs no check
    if (const auto known{speculated_operand(operand_ref, src)}) {
        const auto exact{int_of(comp_.constants(), *known)};
        if (exact && std::ranges::contains(n->enum_values, *exact)) { return {}; }
    }

    return enum_value_guard(*value, src);
}

auto analyzer::packed_fields_guard(const place& whole, const source& src) -> result<void> {
    const auto& st{whole.pointee->get_data().as<types::struct_t>()};
    for (usize i{0}; i < st.fields.size(); ++i) {
        auto&      field_type{st.type_at(i)};
        const auto at{packed{*this}.packed_place(whole, i, field_type)};
        const auto inner{field_type.get_data().as_opt<types::struct_t>()};
        if (inner && inner->is_bit_packed()) {
            TRY(packed_fields_guard(at, src));
        } else if (field_type.get_kind() == types::type_kind::ENUM) {
            TRY(enum_value_guard(packed{*this}.packed_read(at), src));
        } else if (field_type.get_kind() == types::type_kind::REFERENCE) {
            // A reference is never null
            auto&            usize_type{builtin(types::type_kind::USIZE)};
            auto&            bool_type{builtin(types::type_kind::BOOL)};
            const gir::value address{builder_.emit_cast(instruction_kind::INT_FROM_PTR,
                                                        packed{*this}.packed_read(at),
                                                        usize_type),
                                     usize_type};
            const gir::value set{
                builder_.emit_binary(instruction_kind::NE, address, usize_constant(0), bool_type),
                bool_type};
            TRY(guard(set, gir::checks::NULL_REFERENCE, src));
        }
    }

    return {};
}

auto analyzer::enum_value_guard(const gir::value& value, const source& src) -> result<void> {
    const auto en{value.type->get_data().as_opt<types::enum_t>()};
    const auto n{comp_.nominal_of(*value.type)};
    if (!en || en->non_exhaustive || !n || n->enum_values.empty()) { return {}; }

    // An enum with a variant for every value of its integer can't hold a wrong one
    if (const auto bits{domain_of(en->underlying).bits};
        bits < 64 && n->enum_values.size() >= (u64{1} << bits)) {
        return {};
    }

    // Valid when the raw value is any variant's, compared in the enum's own integer type
    auto&                    underlying{en->underlying};
    auto&                    pool{comp_.constants()};
    auto&                    bool_type{builtin(types::type_kind::BOOL)};
    const gir::value         raw{builder_.emit_cast(instruction_kind::BIT_CAST, value, underlying),
                                 underlying};
    stdx::option<gir::value> ok;
    for (const auto& variant : n->enum_values) {
        const auto       rhs{constant(intern_int(pool, variant, underlying), underlying)};
        const gir::value eq{builder_.emit_binary(instruction_kind::EQ, raw, rhs, bool_type),
                            bool_type};
        ok.emplace(ok ? gir::value{builder_.emit_binary(instruction_kind::OR, *ok, eq, bool_type),
                                   bool_type}
                      : eq);
    }

    return guard(*ok, gir::checks::INVALID_ENUM_VALUE, src);
}

} // namespace ghoti::sema::analysis
