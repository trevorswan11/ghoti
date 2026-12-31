#include "math.hh"

#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arith.hh"
#include "calls.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/semantics.hh"
#include "init.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/float_math.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types.hh"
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

namespace {

// A typed integer's bits in its own domain
[[nodiscard]] auto domain_bits(const big_int& v, semantics::int_domain domain) -> u128 {
    return semantics::to_domain(v.is_negative() ? static_cast<u128>(*v.to_i128()) : *v.to_u128(),
                                domain);
}

[[nodiscard]] auto from_domain(u128 bits, semantics::int_domain domain) -> big_int {
    return domain.is_signed ? big_int{semantics::signed_value(bits, domain)}
                            : big_int{semantics::unsigned_value(bits, domain)};
}

} // namespace

auto math::builtin_bit_count(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 1, src));
    const auto given{TRY(a_.resolve_value(args.front(), src))};
    const auto arg{TRY(a_.read_through_reference(given, src))};
    if (types::is_vector(a_.type_of(arg))) { return vector_math(which, {arg}, stdx::none, src); }
    if (which == syntax::builtin_t::BYTE_SWAP || which == syntax::builtin_t::BIT_REVERSE) {
        return reverse_of(which, arg, src);
    }
    return bit_count_of(which, arg, src);
}

auto math::reverse_of(syntax::builtin_t which, const operand& arg, const source& src)
    -> result<operand> {
    auto&       type{a_.type_of(arg)};
    const auto& ctx{a_.comp_.ctx()};
    const auto  kind{type.get_kind()};
    const auto  name{syntax::builtin_name(which)};
    const bool  bytes{which == syntax::builtin_t::BYTE_SWAP};
    const auto  op{bytes ? semantics::int_unary_op::BYTE_SWAP
                         : semantics::int_unary_op::BIT_REVERSE};
    // An untyped integer has no width to reverse within
    if (kind == types::type_kind::COMPTIME_INT) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{0}' needs an integer of a known width; give the operand "
                        "a type, like `{0}(@as(u32, x))`",
                        name));
    }

    if (!types::is_integer(kind)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' operand must be an integer type; found '{}'",
                                           name,
                                           ctx.type_display_name(type)));
    }

    const auto domain{a_.domain_of(type)};
    if (bytes && domain.bits % 8 != 0) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'@byteSwap' swaps whole bytes, but '{}' has {} bits",
                                           ctx.type_display_name(type),
                                           domain.bits));
    }

    if (const auto known{a_.comptime_value(arg)}) {
        // An undefined operand gives an undefined result
        if (known_is<ip::undefined_value>(a_.comp_.constants(), *known)) {
            return operand{a_.comp_.constants().intern(ip::undefined_value{}, type)};
        }
        const auto value{int_of(a_.comp_.constants(), *known)};
        ASSERT(value, "a known integer operand that isn't undefined is a number");
        if (!arith{a_}.folds_exactly(type)) {
            const auto reversed{semantics::fold_wide_unary(op, domain, *value)};
            return operand{intern_int(a_.comp_.constants(), *reversed, type)};
        }

        const auto reversed{semantics::fold_int_unary(op, domain, domain_bits(*value, domain))};
        ASSERT(reversed, "a byte swap or bit reversal of a checked operand can't fault");
        return operand{intern_int(a_.comp_.constants(), from_domain(*reversed, domain), type)};
    }

    TRY(a_.require_runtime(src));
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(a_.as_runtime(arg, src)));
    const auto result{a_.builder_.emit_builtin_call(name, std::move(call_args), type)};
    return operand{gir::value{*result, type}};
}

auto math::bit_count_of(syntax::builtin_t which, const operand& arg, const source& src)
    -> result<operand> {
    const auto  name{syntax::builtin_name(which)};
    const auto& type{a_.type_of(arg)};
    auto&       ctx{a_.comp_.ctx()};
    const auto  kind{type.get_kind()};
    // An untyped integer counts within an `i32`
    if (kind == types::type_kind::COMPTIME_INT) {
        auto&      i32_type{ctx.get_int(32, true)};
        const auto known{a_.comptime_value(arg)};
        const auto value{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
        if (!value || !value->fits(32, true)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::LITERAL_OUT_OF_RANGE,
                                   fmt::format("'{}' counts an untyped integer as an `i32`, which "
                                               "this one doesn't fit",
                                               name));
        }
        return bit_count_of(
            which, TRY(a_.coerce_to(arg, i32_type, src, {.what = use_site::kind::STORE})), src);
    }

    if (!types::is_integer(kind)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' operand must be an integer type; found '{}'",
                                           name,
                                           ctx.type_display_name(type)));
    }

    const auto domain{a_.domain_of(type)};
    auto&      result_type{ctx.get_int(static_cast<u16>(std::bit_width(u64{domain.bits})), false)};
    const auto op{which == syntax::builtin_t::CLZ   ? semantics::int_unary_op::CLZ
                  : which == syntax::builtin_t::CTZ ? semantics::int_unary_op::CTZ
                                                    : semantics::int_unary_op::POPCOUNT};
    if (const auto known{a_.comptime_value(arg)}) {
        // An undefined operand gives an undefined result
        if (known_is<ip::undefined_value>(a_.comp_.constants(), *known)) {
            return operand{a_.comp_.constants().intern(ip::undefined_value{}, result_type)};
        }
        const auto value{int_of(a_.comp_.constants(), *known)};
        ASSERT(value, "a known integer operand that isn't undefined is a number");
        if (!arith{a_}.folds_exactly(type)) {
            return operand{intern_int(a_.comp_.constants(),
                                      *semantics::fold_wide_unary(op, domain, *value),
                                      result_type)};
        }

        const auto count{semantics::fold_int_unary(op, domain, domain_bits(*value, domain))};
        ASSERT(count, "a bit count of an integer folds");
        return operand{intern_int(a_.comp_.constants(), big_int{*count}, result_type)};
    }

    TRY(a_.require_runtime(src));
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(a_.as_runtime(arg, src)));
    const auto result{a_.builder_.emit_builtin_call(name, std::move(call_args), result_type)};
    return operand{gir::value{*result, result_type}};
}

auto math::builtin_abs(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(a_.expect_arity(args, 1, src));
    const auto given{TRY(a_.resolve_value(args.front(), src))};
    const auto arg{TRY(a_.read_through_reference(given, src))};
    if (types::is_vector(a_.type_of(arg))) {
        return vector_math(syntax::builtin_t::ABS, {arg}, stdx::none, src);
    }

    return abs_of(arg, src);
}

auto math::abs_of(const operand& arg, const source& src) -> result<operand> {
    auto& type{a_.type_of(arg)};
    auto& pool{a_.comp_.constants()};
    if (!types::is_numeric(type.get_kind())) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'@abs' operand must be a number; found '{}'",
                                           a_.comp_.ctx().type_display_name(type)));
    }

    // An unsigned value is its own magnitude, and `llvm.abs` would read it as signed
    if (types::is_unsigned_integer(type)) { return arg; }

    if (const auto known{a_.comptime_value(arg)}) {
        const auto& value{pool.value_at(*known)};
        if (const auto f{value.data.as_opt<f128>()}) {
            const f128 magnitude{f->abs()};
            return operand{pool.intern(magnitude, type)};
        }

        if (value.data.is<ip::undefined_value>()) {
            return operand{pool.intern(ip::undefined_value{}, type)};
        }
        const auto i{int_of(value)};
        ASSERT(i, "`@abs` is checked to take a number");
        if (types::is_comptime_numeric(type.get_kind())) {
            return operand{intern_int(pool, i->abs(), type)};
        }

        const auto domain{a_.domain_of(type)};
        if (!arith{a_}.folds_exactly(type)) {
            if (const auto wide{
                    semantics::fold_wide_unary(semantics::int_unary_op::ABS, domain, *i)}) {
                return operand{intern_int(pool, *wide, type)};
            }
        } else if (const auto folded{semantics::fold_int_unary(
                       semantics::int_unary_op::ABS, domain, domain_bits(*i, domain))}) {
            return operand{intern_int(pool, from_domain(*folded, domain), type)};
        }

        // `@abs` only faults on the minimum
        if (a_.is_comptime()) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   semantics::describe(semantics::int_fault::OVERFLOW_,
                                                       domain,
                                                       a_.comp_.ctx().type_display_name(type)));
        }
    }

    TRY(a_.require_runtime(src));
    ASSERT(!types::is_comptime_numeric(type.get_kind()), "an untyped number is always known");

    // `@abs(MIN)` panics like the negation it mirrors
    const bool checked{
        a_.runtime_safety() && types::is_integer(type.get_kind()) &&
        !gir::checks::checks_of(semantics::int_unary_op::ABS, types::is_signed_integer(type))
             .empty()};
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(a_.as_runtime(arg, src)));
    const auto result{a_.builder_.emit_builtin_call(
        "@abs", std::move(call_args), type, stdx::none, stdx::none, stdx::none, checked)};
    return operand{gir::value{*result, type}};
}

auto math::builtin_binary_math(syntax::builtin_t    which,
                               gsl::span<const ref> args,
                               const source&        src) -> result<operand> {
    TRY(a_.expect_arity(args, 2, src));
    const auto lhs_given{TRY(a_.resolve_value(args[0], src))};
    const auto rhs_given{TRY(a_.resolve_value(args[1], src))};
    const auto lhs{TRY(a_.read_through_reference(lhs_given, src))};
    const auto rhs{TRY(a_.read_through_reference(rhs_given, src))};
    if (types::is_vector(a_.type_of(lhs)) || types::is_vector(a_.type_of(rhs))) {
        return vector_math(which, {lhs, rhs}, stdx::none, src);
    }

    return binary_math_of(which, lhs, rhs, src);
}

auto math::binary_math_of(syntax::builtin_t which,
                          const operand&    lhs,
                          const operand&    rhs,
                          const source&     src) -> result<operand> {
    const auto name{syntax::builtin_name(which)};
    auto&      ctx{a_.comp_.ctx()};
    auto&      pool{a_.comp_.constants()};

    const bool  floats_ok{which == syntax::builtin_t::MIN || which == syntax::builtin_t::MAX};
    const auto& lhs_type{a_.type_of(lhs)};
    const auto& rhs_type{a_.type_of(rhs)};
    const auto  accepts{[&](const types::type& t) {
        return floats_ok ? types::is_numeric(t.get_kind())
                         : types::is_integer(t.get_kind()) ||
                               t.get_kind() == types::type_kind::COMPTIME_INT;
    }};
    if (!accepts(lhs_type) || !accepts(rhs_type)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("'{}' expects two {} operands; found '{}' and '{}'",
                                           name,
                                           floats_ok ? "numeric" : "integer",
                                           ctx.type_display_name(lhs_type),
                                           ctx.type_display_name(rhs_type)));
    }

    const std::array operands{lhs, rhs};
    auto&            peer{*TRY(a_.peer_type(operands, src, name))};
    const bool       both_known{a_.comptime_value(lhs) && a_.comptime_value(rhs)};
    auto&            work{both_known || !types::is_comptime_numeric(peer.get_kind())
                              ? peer
                              : ctx.default_concrete(peer)};
    const auto       l{TRY(a_.coerce_to(lhs, work, src, {.what = use_site::kind::STORE}))};
    const auto       r{TRY(a_.coerce_to(rhs, work, src, {.what = use_site::kind::STORE}))};

    if (both_known) {
        const auto& lv{pool.value_at(*a_.comptime_value(l))};
        const auto& rv{pool.value_at(*a_.comptime_value(r))};
        if (const auto lf{lv.data.as_opt<f128>()}) {
            const auto rf{rv.data.as_opt<f128>()};
            const auto op{semantics::float_op_of(which)};
            const auto format{types::float_format_of(work)};
            ASSERT(rf && op, "both operands take the float type they work in");
            const f128 left{*lf};
            const f128 right{*rf};
            return operand{pool.intern(
                semantics::fold_float(*op, format.value_or(float_format::QUAD), left, right),
                work)};
        }

        const auto li{int_of(lv)};
        const auto ri{int_of(rv)};
        if (!li || !ri) {
            ASSERT(lv.data.is<ip::undefined_value>() || rv.data.is<ip::undefined_value>(),
                   "known integer operands that aren't undefined are numbers");
            return operand{pool.intern(ip::undefined_value{}, work)};
        }
        if (work.get_kind() == types::type_kind::COMPTIME_INT) {
            if (!floats_ok) { return untyped_division(which, *li, *ri, work, src); }

            const bool less{*li < *ri};
            const bool pick_left{which == syntax::builtin_t::MIN ? less : !less};
            return operand{intern_int(pool, pick_left ? *li : *ri, work)};
        }

        const auto op{semantics::int_op_of(which)};
        ASSERT(op, "every two-operand math builtin has an integer operation");

        const auto domain{a_.domain_of(work)};
        const auto folded{[&] -> semantics::int_result<big_int> {
            if (!arith{a_}.folds_exactly(work)) {
                return semantics::fold_wide_int(*op, domain, *li, *ri);
            }
            const auto bits{semantics::fold_int(
                *op, domain, domain_bits(*li, domain), domain_bits(*ri, domain))};
            if (!bits) { return stdx::err{bits.error()}; }
            return from_domain(*bits, domain);
        }()};
        if (folded) { return operand{intern_int(pool, *folded, work)}; }
        if (a_.is_comptime()) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::COMPTIME_EVALUATION_FAILED,
                semantics::describe(folded.error(), domain, ctx.type_display_name(work)));
        }
    }

    TRY(a_.require_runtime(src));

    // Division by zero and `MIN / -1` panic like the operators they mirror
    const auto int_op{semantics::int_op_of(which)};
    const bool checked{a_.runtime_safety() && types::is_integer(work.get_kind()) && int_op &&
                       !gir::checks::checks_of(*int_op, types::is_signed_integer(work)).empty()};
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(a_.as_runtime(l, src)));
    call_args.emplace_back(TRY(a_.as_runtime(r, src)));
    const auto result{a_.builder_.emit_builtin_call(
        name, std::move(call_args), work, stdx::none, stdx::none, stdx::none, checked)};
    return operand{gir::value{*result, work}};
}

auto math::untyped_division(syntax::builtin_t which,
                            const big_int&    lhs,
                            const big_int&    rhs,
                            types::type&      type,
                            const source&     src) -> result<operand> {
    const auto fail{[&](std::string_view why) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               fmt::format("{} in compile-time constant expression", why));
    }};
    if (rhs.is_zero()) {
        const bool is_rem{which == syntax::builtin_t::REM || which == syntax::builtin_t::MOD};
        return fail(is_rem ? "Modulo by zero" : "Division by zero");
    }

    const auto quotient{lhs / rhs};
    const auto remainder{lhs % rhs};
    const bool rounds_down{!remainder.is_zero() && lhs.is_negative() != rhs.is_negative()};
    const auto value{[&] -> stdx::option<big_int> {
        switch (which) {
        case syntax::builtin_t::DIV_TRUNC: return quotient;
        case syntax::builtin_t::DIV_FLOOR:
            return rounds_down ? quotient - big_int{i128{1}} : quotient;
        case syntax::builtin_t::DIV_EXACT:
            if (!remainder.is_zero()) { return stdx::none; }
            return quotient;
        case syntax::builtin_t::REM: return remainder;
        case syntax::builtin_t::MOD: return rounds_down ? remainder + rhs : remainder;
        default:                     return stdx::none;
        }
    }()};
    if (!value && which == syntax::builtin_t::DIV_EXACT) {
        return fail("Exact division produced a remainder");
    }
    ASSERT(value, "only the division builtins fold untyped integers here");
    return operand{intern_int(a_.comp_.constants(), *value, type)};
}

auto math::builtin_float_math(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 1, src));
    const auto given{TRY(a_.resolve_value(args.front(), src))};
    const auto arg{TRY(a_.read_through_reference(given, src))};
    if (types::is_vector(a_.type_of(arg))) { return vector_math(which, {arg}, stdx::none, src); }
    return float_math_of(which, arg, src);
}

auto math::float_math_of(syntax::builtin_t which, const operand& arg, const source& src)
    -> result<operand> {
    const auto name{syntax::builtin_name(which)};
    auto&      type{a_.type_of(arg)};

    // An untyped operand computes in f128 and rounds like any untyped float later
    if (const auto known{a_.comptime_value(arg)};
        known && types::is_comptime_numeric(type.get_kind())) {
        const auto& value{a_.comp_.constants().value_at(*known)};
        const auto  exact{int_of(value)};
        const auto  number{value.data.as_opt<f128>()};
        const auto  small{exact ? exact->to_i128() : stdx::none};
        if (!number && !small) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::LITERAL_OUT_OF_RANGE,
                fmt::format("'{}' reads an untyped integer within 128 bits", name));
        }
        const f128 input{number ? *number
                                : gir::semantics::float_from_int({.bits = 128, .is_signed = true},
                                                                 static_cast<u128>(*small),
                                                                 float_format::QUAD)};
        const auto function{*semantics::math_function_of(which)};
        // A result past f128's range is an infinity
        auto&      untyped{a_.builtin(types::type_kind::COMPTIME_FLOAT)};
        const auto folded{TRY(fold_math(function, input, untyped, src))};
        const auto result{a_.comp_.constants().intern(folded, untyped)};
        return operand{result};
    }

    if (!types::is_float(type.get_kind()) && !types::is_integer(type.get_kind()) &&
        type.get_kind() != types::type_kind::VECTOR) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' operand must be a float; found '{}'",
                                           name,
                                           a_.comp_.ctx().type_display_name(type)));
    }

    if (types::is_integer(type.get_kind())) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' operand must be a float; found '{}'; convert it with "
                        "`@floatFromInt`",
                        name,
                        a_.comp_.ctx().type_display_name(type)));
    }
    if (!types::is_float(type.get_kind())) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' operand must be a float; found '{}'",
                                           name,
                                           a_.comp_.ctx().type_display_name(type)));
    }

    const auto function{*semantics::math_function_of(which)};
    if (const auto known{a_.comptime_value(arg)}) {
        // A typed operand's result is rounded once, into its own format
        const auto input{known_as<f128>(a_.comp_.constants(), *known)};
        const auto format{types::float_format_of(type)};
        if (!input) { return operand{a_.comp_.constants().intern(ip::undefined_value{}, type)}; }
        ASSERT(format, "a typed float has a format");

        // A result past the type's range is an infinity, as the call gives at runtime (#432)
        const auto folded{TRY(fold_math(function, *input, type, src))};
        return operand{a_.comp_.constants().intern(folded, type)};
    }

    TRY(a_.require_runtime(src));
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(a_.as_runtime(arg, src)));
    const auto result{a_.builder_.emit_builtin_call(name, std::move(call_args), type)};
    return operand{gir::value{*result, type}};
}

auto math::builtin_mul_add(gsl::span<const ref> args, const source& src) -> result<operand> {
    // `T` may be left out, as the type of the operands
    TRY(a_.expect_arity(args, 3, 4, src));
    const bool           names_type{args.size() == 4};
    std::vector<operand> values;
    for (const auto arg : args.subspan(names_type ? 1 : 0)) {
        const auto given{TRY(a_.resolve_value(arg, src))};
        values.emplace_back(TRY(a_.read_through_reference(given, src)));
    }

    stdx::option<types::type&> type;
    if (names_type) {
        type.emplace(*TRY(a_.resolve_type(args[0], src)));
    } else {
        for (const auto& value : values) {
            if (!types::is_comptime_numeric(a_.type_of(value).get_kind())) {
                type.emplace(a_.type_of(value));
                break;
            }
        }
    }
    if (!type) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "cannot infer the type of '@mulAdd' from untyped operands; write "
                               "'@mulAdd(T, a, b, c)'");
    }

    if (types::is_vector(*type) || std::ranges::any_of(values, [&](const operand& v) {
            return types::is_vector(a_.type_of(v));
        })) {
        return vector_math(syntax::builtin_t::MUL_ADD, std::move(values), *type, src);
    }

    return mul_add_of(*type, values, src);
}

auto math::fold_math(math_function function, f128 x, types::type& type, const source& src)
    -> result<f128> {
    const auto format{types::float_format_of(type).value_or(float_format::QUAD)};
    const bool exact{function == math_function::SQRT || function == math_function::FLOOR ||
                     function == math_function::CEIL || function == math_function::TRUNC};
    if (exact) { return evaluate_traced(function, x, format).value; }

    // The kernel takes the float it is named for, with `comptime_float` computing in f128
    auto& operand_type{type.get_kind() == types::type_kind::COMPTIME_FLOAT
                           ? a_.builtin(types::type_kind::F128)
                           : type};
    constexpr std::array<std::string_view, 5> suffixes{"f16", "f32", "f64", "f80", "f128"};
    const auto                                name{
        fmt::format("{}_{}", math_function_name(function), suffixes[static_cast<usize>(format)])};
    auto& kernel{*TRY(a_.comp_.math_kernel(function, name, a_.u_, src))};

    auto&      pool{a_.comp_.constants()};
    const auto arg{gir::value::constant(pool, x, operand_type).constant_index()};
    const auto scope{a_.comptime_scope()};
    const auto out{TRY(calls{a_}.call_with(kernel, {operand{arg}}, src, false))};
    const auto known{a_.comptime_value(out)};
    ASSERT(known, "a kernel run at compile time on a known float returns one");
    const auto value{known_as<f128>(pool, *known)};
    ASSERT(value, "a math kernel returns a float");
    return *value;
}

auto math::mul_add_of(types::type& type, gsl::span<const operand> values, const source& src)
    -> result<operand> {
    const auto& ctx{a_.comp_.ctx()};
    auto&       pool{a_.comp_.constants()};
    if (!types::is_numeric(type.get_kind()) || types::is_comptime_numeric(type.get_kind())) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'@mulAdd' needs a number type; found '{}'", ctx.type_display_name(type)));
    }

    // Every operand is a `T`
    std::vector<operand> typed;
    for (const auto& value : values) {
        const auto& from{a_.type_of(value)};
        if (!a_.is_untyped_literal(value) && !types::is_comptime_numeric(from.get_kind()) &&
            !types::is_assignable(from, type)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::OPERATOR_TYPE_MISMATCH,
                                   fmt::format("'@mulAdd' operands must be '{}'; found '{}'",
                                               ctx.type_display_name(type),
                                               ctx.type_display_name(from)));
        }

        typed.emplace_back(TRY(a_.coerce_to(value, type, src, {.what = use_site::kind::STORE})));
    }

    // Known operands fold with one rounding, or as `a * b + c` for integers
    const auto a{a_.comptime_value(typed[0])};
    const auto b{a_.comptime_value(typed[1])};
    const auto c{a_.comptime_value(typed[2])};
    if (a && b && c) {
        if (const auto format{types::float_format_of(type)}) {
            const auto fa{known_as<f128>(pool, *a)};
            const auto fb{known_as<f128>(pool, *b)};
            const auto fc{known_as<f128>(pool, *c)};
            if (!fa || !fb || !fc) { return operand{pool.intern(ip::undefined_value{}, type)}; }
            const f128 x{*fa};
            const f128 y{*fb};
            const f128 z{*fc};
            return operand{pool.intern(fused_multiply_add(x, y, z, *format), type)};
        }

        const binary_info mul{.kind = gir::instruction_kind::MUL, .cls = op_class::ARITHMETIC};
        const binary_info add{.kind = gir::instruction_kind::ADD, .cls = op_class::ARITHMETIC};
        if (const auto product{TRY(arith{a_}.fold_binary(mul, type, typed[0], typed[1], src))}) {
            if (const auto sum{TRY(arith{a_}.fold_binary(add, type, *product, typed[2], src))}) {
                return *sum;
            }
        }
    }

    TRY(a_.require_runtime(src));
    std::vector<gir::value> call_args;
    call_args.reserve(typed.size());
    for (const auto& value : typed) { call_args.emplace_back(TRY(a_.as_runtime(value, src))); }
    const auto result{a_.builder_.emit_builtin_call("@mulAdd", std::move(call_args), type)};
    return operand{gir::value{*result, type}};
}

auto math::math_lane(syntax::builtin_t        which,
                     gsl::span<const operand> lanes,
                     types::type&             lane,
                     const source&            src) -> result<operand> {
    using syntax::builtin_t;
    switch (which) {
    case builtin_t::CLZ:
    case builtin_t::CTZ:
    case builtin_t::POP_COUNT:   return bit_count_of(which, lanes[0], src);
    case builtin_t::BYTE_SWAP:
    case builtin_t::BIT_REVERSE: return reverse_of(which, lanes[0], src);
    case builtin_t::ABS:         return abs_of(lanes[0], src);
    case builtin_t::MUL_ADD:     return mul_add_of(lane, lanes, src);
    case builtin_t::MIN:
    case builtin_t::MAX:
    case builtin_t::DIV_TRUNC:
    case builtin_t::DIV_FLOOR:
    case builtin_t::DIV_EXACT:
    case builtin_t::REM:
    case builtin_t::MOD:         return binary_math_of(which, lanes[0], lanes[1], src);
    default:                     return float_math_of(which, lanes[0], src);
    }
}

auto math::vector_math(syntax::builtin_t          which,
                       std::vector<operand>       values,
                       stdx::option<types::type&> declared,
                       const source&              src) -> result<operand> {
    using syntax::builtin_t;
    auto&      ctx{a_.comp_.ctx()};
    auto&      pool{a_.comp_.constants()};
    const auto name{syntax::builtin_name(which)};
    const auto fail{[&](std::string message) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}': {}", name, std::move(message)));
    }};

    // The vector every operand takes the lanes of, a scalar broadcasting to them
    auto&      shape{[&] -> types::type& {
        if (declared && types::is_vector(*declared)) { return *declared; }
        for (const auto& v : values) {
            if (types::is_vector(a_.type_of(v))) { return a_.type_of(v); }
        }

        return *declared;
    }()};
    const auto vec{*types::vector_of(shape)};
    auto&      lane{vec.underlying};
    for (const auto& v : values) {
        auto& t{a_.type_of(v)};
        if (types::is_vector(t) && (types::vector_of(t)->len != vec.len ||
                                    !types::is_same_unqualified(types::lane_type_of(t), lane))) {
            return fail(fmt::format("expects a '{}'; found '{}'",
                                    ctx.type_display_name(shape),
                                    ctx.type_display_name(t)));
        }
    }

    const bool is_int{types::is_integer(lane.get_kind())};
    const bool is_float{types::is_float(lane.get_kind())};
    const auto lanes_must_be{[&](bool fits, std::string_view what) -> result<void> {
        if (fits) { return {}; }
        return fail(
            fmt::format("expects {} lanes; found '{}'", what, ctx.type_display_name(shape)));
    }};
    auto&      same_shape{ctx.get_vector(types::mut::CONSTANT, vec.len, ctx.as_lane(lane))};
    auto*      result_type{&same_shape};
    switch (which) {
    case builtin_t::CLZ:
    case builtin_t::CTZ:
    case builtin_t::POP_COUNT: {
        TRY(lanes_must_be(is_int, "integer"));
        const auto bits{std::bit_width(u64{a_.domain_of(lane).bits})};
        result_type = &ctx.get_vector(
            types::mut::CONSTANT, vec.len, ctx.get_int(static_cast<u16>(bits), false));
        break;
    }
    case builtin_t::BYTE_SWAP:
        TRY(lanes_must_be(is_int && a_.domain_of(lane).bits % 8 == 0, "whole-byte integer"));
        break;
    case builtin_t::BIT_REVERSE: TRY(lanes_must_be(is_int, "integer")); break;
    case builtin_t::ABS:
    case builtin_t::MIN:
    case builtin_t::MAX:
    case builtin_t::MUL_ADD:     TRY(lanes_must_be(is_int || is_float, "integer or float")); break;
    case builtin_t::DIV_TRUNC:
    case builtin_t::DIV_FLOOR:
    case builtin_t::DIV_EXACT:
    case builtin_t::REM:
    case builtin_t::MOD:         TRY(lanes_must_be(is_int, "integer")); break;
    default:                     TRY(lanes_must_be(is_float, "float")); break;
    }
    if (which == builtin_t::ABS && types::is_unsigned_integer(lane)) { return values.front(); }

    // Every operand is the vector itself, a scalar operand splat into its lanes
    std::vector<operand> widened;
    widened.reserve(values.size());
    for (const auto& v : values) {
        widened.emplace_back(TRY(vectors{a_}.vector_operand(v, lane, vec.len, src)));
    }

    // Known lanes fold one at a time, otherwise the whole call runs at runtime
    std::vector<std::vector<ip::index>> known;
    for (const auto& w : widened) {
        if (const auto lanes{vectors{a_}.lanes_of(w, vec.len)}) { known.emplace_back(*lanes); }
    }

    const auto fold_lane{[&](u32 i) -> result<stdx::option<ip::index>> {
        std::vector<operand> lane_values;
        lane_values.reserve(known.size());
        for (const auto& k : known) { lane_values.emplace_back(k[i]); }
        const auto scope{a_.comptime_scope()};
        return a_.comptime_value(TRY(math_lane(which, lane_values, lane, src)));
    }};
    if (known.size() == widened.size() && a_.is_comptime()) {
        std::vector<stdx::option<ip::index>> out;
        for (u32 i{0}; i < known.front().size(); ++i) {
            const auto index{TRY(fold_lane(i))};
            ASSERT(index, "a lane of known operands folds at compile time");
            out.emplace_back(*index);
        }

        return operand{pool.intern(ip::aggregate_value{std::move(out)}, *result_type)};
    }

    if (known.size() == widened.size()) {
        const auto                           before{a_.comp_.speculate()};
        std::vector<stdx::option<ip::index>> out;
        for (u32 i{0}; i < known.front().size(); ++i) {
            const auto index{fold_lane(i)};
            if (!index || !*index) { break; }
            out.emplace_back(**index);
        }

        if (out.size() == known.front().size()) {
            return operand{pool.intern(ip::aggregate_value{std::move(out)}, *result_type)};
        }
        a_.comp_.abandon(before);
    }

    TRY(a_.require_runtime(src));
    std::vector<gir::value> call_args;
    for (usize i{0}; i < values.size(); ++i) {
        call_args.emplace_back(TRY(vectors{a_}.runtime_lanes(values[i], widened[i], src)));
    }

    // Division by zero, `MIN / -1` and `@abs(MIN)` panic in any lane like the operators they mirror
    const auto int_op{semantics::int_op_of(which)};
    const bool signed_lane{types::is_signed_integer(lane)};
    const bool checked{
        a_.runtime_safety() && is_int &&
        ((int_op && !gir::checks::checks_of(*int_op, signed_lane).empty()) ||
         (which == builtin_t::ABS &&
          !gir::checks::checks_of(semantics::int_unary_op::ABS, signed_lane).empty()))};
    const auto result{a_.builder_.emit_builtin_call(
        name, std::move(call_args), *result_type, stdx::none, stdx::none, stdx::none, checked)};
    return operand{gir::value{*result, *result_type}};
}

auto math::builtin_overflow(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto name{syntax::builtin_name(which)};
    TRY(a_.expect_arity(args, 2, src));
    auto&       ctx{a_.comp_.ctx()};
    const auto  display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    const auto  lhs_given{TRY(a_.resolve_value(args[0], src))};
    const auto  rhs_given{TRY(a_.resolve_value(args[1], src))};
    const auto  lhs{TRY(a_.read_through_reference(lhs_given, src))};
    const auto  rhs{TRY(a_.read_through_reference(rhs_given, src))};
    auto&       lhs_type{a_.type_of(lhs)};
    const auto& rhs_type{a_.type_of(rhs)};
    const bool  is_shift{which == syntax::builtin_t::SHL_WITH_OVERFLOW};

    // The wrapped result lands in a slot, read back beside the flag as `struct { T, bool }`
    const auto paired{[&](gir::value a, gir::value b, types::type& wrapped, types::type& flag)
                          -> result<operand> {
        const auto              slot{a_.builder_.emit_alloca(wrapped)};
        std::vector<gir::value> call_args{std::move(a), std::move(b), gir::value{slot, wrapped}};
        const auto overflowed{a_.builder_.emit_builtin_call(name, std::move(call_args), flag)};
        const gir::value value{a_.builder_.emit_load(gir::value{slot, wrapped}, wrapped), wrapped};
        const std::array<gsl::not_null<types::type*>, 2> elements{&wrapped, &flag};
        const std::array values{operand{value}, operand{gir::value{*overflowed, flag}}};
        return initializers{a_}.build_fields(
            *TRY(type_checks{a_}.tuple_type(elements, false, src)), values, src);
    }};

    // A vector's lanes each overflow on their own, a scalar operand taking every lane
    const auto vec{types::vector_of(lhs_type) ? types::vector_of(lhs_type)
                                              : types::vector_of(rhs_type)};
    if (vec) {
        auto& lane{vec->underlying};
        auto& shape{ctx.get_vector(types::mut::CONSTANT, vec->len, ctx.as_lane(lane))};
        if (!types::is_integer(lane.get_kind())) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("'{}': expects integer lanes; found '{}'",
                            name,
                            display(types::vector_of(lhs_type) ? lhs_type : rhs_type)));
        }

        TRY(a_.require_runtime(src));
        const auto a{TRY(vectors{a_}.vector_operand(lhs, lane, vec->len, src))};
        const auto b{TRY(vectors{a_}.vector_operand(rhs, lane, vec->len, src))};
        const auto a_lanes{TRY(vectors{a_}.runtime_lanes(lhs, a, src))};
        const auto b_lanes{TRY(vectors{a_}.runtime_lanes(rhs, b, src))};
        return paired(
            a_lanes, b_lanes, shape, ctx.with_lane(shape, a_.builtin(types::type_kind::BOOL)));
    }

    // A shift's count is not a peer of the value shifted, the other operands meet at their peer
    const auto int_like{[](const types::type& t) { return is_int_like(t); }};
    if (!int_like(lhs_type) || !int_like(rhs_type)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::OPERATOR_TYPE_MISMATCH,
                               fmt::format("'{}' expects two integer operands; found '{}' and '{}'",
                                           name,
                                           display(lhs_type),
                                           display(rhs_type)));
    }

    const std::array operands{lhs, rhs};
    auto&            peer{is_shift ? lhs_type : *TRY(a_.peer_type(operands, src))};
    if (peer.get_kind() == types::type_kind::COMPTIME_INT) {
        return a_.comp_.report(a_.u_,
                               a_.arg_src(src, 0).value_or(src),
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' needs an operand with an integer type to wrap in; "
                                           "give one a type",
                                           name));
    }

    // Both operands become the result's type, except a typed shift count
    auto&      wrapped{*ctx.pool.value_type(peer)};
    const bool untyped_count{rhs_type.get_kind() == types::type_kind::COMPTIME_INT};
    const auto a{TRY(a_.coerce_to(lhs, wrapped, src, {.what = use_site::kind::STORE}))};
    const auto b{!is_shift || untyped_count
                     ? TRY(a_.coerce_to(rhs, wrapped, src, {.what = use_site::kind::STORE}))
                     : rhs};
    if (const auto folded{TRY(fold_overflow(which, a, b, wrapped, src))}) { return *folded; }

    TRY(a_.require_runtime(src));
    const auto a_value{TRY(a_.as_runtime(a, src))};
    const auto b_value{TRY(a_.as_runtime(b, src))};
    return paired(a_value, b_value, wrapped, a_.builtin(types::type_kind::BOOL));
}

auto math::fold_overflow(syntax::builtin_t which,
                         const operand&    lhs,
                         const operand&    rhs,
                         types::type&      wrapped,
                         const source&     src) -> result<stdx::option<operand>> {
    auto&      pool{a_.comp_.constants()};
    const auto a_known{a_.comptime_value(lhs)};
    const auto b_known{a_.comptime_value(rhs)};
    const auto a{a_known ? int_of(pool, *a_known) : stdx::none};
    const auto b{b_known ? int_of(pool, *b_known) : stdx::none};
    if (!a || !b) { return stdx::none; }

    const auto domain{a_.domain_of(wrapped)};
    if (which == syntax::builtin_t::SHL_WITH_OVERFLOW) {
        const auto count{b->to_u128()};
        if (!count || *count >= domain.bits) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::COMPTIME_EVALUATION_FAILED,
                                   fmt::format("'@shlWithOverflow' shifts a {}-bit integer by {}",
                                               domain.bits,
                                               b->to_string()));
        }
    }

    const auto exact{[&] {
        switch (which) {
        case syntax::builtin_t::ADD_WITH_OVERFLOW: return *a + *b;
        case syntax::builtin_t::SUB_WITH_OVERFLOW: return *a - *b;
        case syntax::builtin_t::MUL_WITH_OVERFLOW: return *a * *b;
        default:                                   return a->shl(static_cast<u64>(*b->to_u128()));
        }
    }()};

    // The flag says whether the exact result didn't fit what wraps it
    const auto result{wrap_int(exact, domain.bits, domain.is_signed)};
    auto&      flag{a_.builtin(types::type_kind::BOOL)};
    const std::array<gsl::not_null<types::type*>, 2> elements{&wrapped, &flag};
    auto& pair{*TRY(type_checks{a_}.tuple_type(elements, false, src))};
    const std::vector<stdx::option<ip::index>> values{intern_int(pool, result, wrapped),
                                                      pool.intern(result != exact, flag)};
    return operand{pool.intern(ip::aggregate_value{values}, pair)};
}

auto math::byte_count(const gir::value& count, usize elem_bytes) -> gir::value {
    if (elem_bytes == 1) { return count; }
    auto& usize_type{a_.builtin(types::type_kind::USIZE)};
    return gir::value{a_.builder_.emit_binary(gir::instruction_kind::MUL,
                                              count,
                                              a_.usize_constant(static_cast<u64>(elem_bytes)),
                                              usize_type),
                      usize_type};
}

auto math::analyze_mem_view(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    const auto  arg_ref{a_.mod().data_of(inst).un.operand};
    const auto  role{a_.mod().data_of(inst).un.aux};
    auto        given{TRY(a_.resolve_value(arg_ref, src))};

    // At compile time the buffer itself is copied through
    if (a_.is_comptime()) {
        const bool lent{role == MEM_VIEW_SOURCE &&
                        a_.type_of(given).get_kind() == types::type_kind::REFERENCE};
        const auto held{lent ? TRY(a_.comptime_deref(given, src)) : stdx::none};
        return held ? *held : given;
    }
    a_.mem_views_.insert_or_assign(inst, TRY(buffer_view(arg_ref, given, role, src)));
    return a_.void_value();
}

auto math::buffer_view(ref arg_ref, const operand& given, u32 role, const source& src)
    -> result<mem_view> {
    const bool is_dest{role != MEM_VIEW_SOURCE};
    auto&      ctx{a_.comp_.ctx()};
    auto&      usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&      byte_ptr{ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))};
    const auto layout{ctx.target_info.layout};
    // What is copied from may be an array behind a reference
    auto&      written{a_.type_of(given)};
    const auto held{!is_dest && written.get_kind() == types::type_kind::REFERENCE
                        ? types::pointee_of(written)
                        : stdx::none};
    const bool lent{held && held->get_data().is<types::array>()};
    auto&      type{lent ? *held : written};
    const auto immutable{[&] {
        if (role == MEM_VIEW_RANGE) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::ASSIGNMENT_TO_CONST,
                "Cannot copy into a slice of immutable elements; the destination "
                "needs `mut` elements");
        }

        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format(
                "'{}' cannot write through an immutable destination; use a `mut` slice or a "
                "`let mut` array",
                syntax::builtin_name(static_cast<syntax::builtin_t>(role - MEM_VIEW_BUILTIN))));
    }};
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        // An array is reached where it lives
        const auto base{lent ? TRY(a_.pointer_place(given, src))
                             : TRY(a_.address_of(arg_ref, src))};
        if (is_dest && !base.is_mutable) { return immutable(); }
        // An element type that failed has no layout to size, and reported why
        if (is_dest) { TRY(a_.layout_ready(arr->underlying, src)); }
        const auto first{
            a_.builder_.emit_get_element_ptr(base.address, {a_.usize_constant(0)}, byte_ptr)};
        const auto count{a_.length_constant(arr->len)};
        return mem_view{
            .data  = gir::value{first, byte_ptr},
            .count = count,
            .bytes = is_dest ? stdx::option<gir::value>{byte_count(
                                   count, gir::size_of(arr->underlying, layout))}
                             : stdx::none,
            .elem  = arr->underlying,
        };
    }

    const auto slice{type.get_data().as_opt<types::slice>()};
    if (!slice) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("{} needs a slice or an array; found '{}'",
                        role < MEM_VIEW_BUILTIN
                            ? std::string{"What is copied from"}
                            : fmt::format("'{}'",
                                          syntax::builtin_name(static_cast<syntax::builtin_t>(
                                              role - MEM_VIEW_BUILTIN))),
                        a_.comp_.ctx().type_display_name(type)));
    }
    if (is_dest && type.is_constant()) { return immutable(); }
    if (is_dest) { TRY(a_.layout_ready(slice->underlying, src)); }
    const auto value{TRY(a_.as_runtime(given, src))};
    const auto slot{a_.spill(value, type, false).address};
    const auto ptr_at{
        a_.builder_.emit_get_element_ptr(slot, {a_.usize_constant(SLICE_PTR_FIELD)}, byte_ptr)};
    const auto len_at{
        a_.builder_.emit_get_element_ptr(slot, {a_.usize_constant(SLICE_LEN_FIELD)}, usize_type)};
    const gir::value data{a_.builder_.emit_load(gir::value{ptr_at, byte_ptr}, byte_ptr), byte_ptr};
    const gir::value count{a_.builder_.emit_load(gir::value{len_at, usize_type}, usize_type),
                           usize_type};
    return mem_view{
        .data  = data,
        .count = count,
        .bytes = is_dest ? stdx::option<gir::value>{byte_count(
                               count, gir::size_of(slice->underlying, layout))}
                         : stdx::none,
        .elem  = slice->underlying,
    };
}

auto math::fill_byte(ip::index value, const types::type& elem, const source& src)
    -> result<stdx::option<u8>> {
    // Only a scalar's bytes are all its storage holds
    switch (elem.get_kind()) {
    case types::type_kind::BOOL: {
        const auto known{a_.comp_.constants().value_at(value).data.as_opt<bool>()};
        if (!known) { return stdx::option<u8>{}; }
        return stdx::option<u8>{static_cast<u8>(*known ? 1 : 0)};
    }
    case types::type_kind::INT:
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE:
    case types::type_kind::ENUM:
    case types::type_kind::F16:
    case types::type_kind::F32:
    case types::type_kind::F64:
    case types::type_kind::F128:  break;
    default:                      return stdx::option<u8>{};
    }

    const auto width{a_.bit_width(elem)};
    if (!width || *width == 0 || *width % 8 != 0) { return stdx::option<u8>{}; }
    const auto bits{TRY(a_.bits_of(value, elem, src))};
    const auto first{static_cast<u8>(*(bits & big_int{u128{0xff}}).to_u128())};
    for (u64 k{1}; k < *width / 8; ++k) {
        if (static_cast<u8>(*(bits.shr(k * 8) & big_int{u128{0xff}}).to_u128()) != first) {
            return stdx::option<u8>{};
        }
    }
    return stdx::option<u8>{first};
}

auto math::fill_each(const mem_view& dest, types::type& elem, const gir::value& value)
    -> result<void> {
    auto&            ctx{a_.comp_.ctx()};
    auto&            pool{a_.comp_.constants()};
    auto&            usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&            bool_type{a_.builtin(types::type_kind::BOOL)};
    auto&            elem_ptr{ctx.get_pointer(types::mut::MUTABLE, elem)};
    const gir::value base{dest.data.data, elem_ptr};
    const auto       counter{a_.builder_.emit_alloca(usize_type)};
    a_.builder_.emit_store(counter, a_.usize_constant(0)).is_initializer = true;

    const auto cond_seg{a_.new_segment()};
    const auto body_seg{a_.new_segment()};
    const auto exit{a_.new_segment()};
    a_.emit_goto(cond_seg);
    a_.switch_to(cond_seg);
    const gir::value at{a_.builder_.emit_load(gir::value{counter, usize_type}, usize_type),
                        usize_type};
    const gir::value within{
        a_.builder_.emit_binary(gir::instruction_kind::LT, at, dest.count, bool_type), bool_type};
    a_.builder_.emit_cond_goto(within, body_seg, exit);

    a_.switch_to(body_seg);
    const auto slot{a_.builder_.emit_get_element_ptr(base, {at}, elem_ptr)};
    a_.builder_.emit_store(gir::value{slot, elem_ptr}, value);
    const gir::value next{
        a_.builder_.emit_binary(gir::instruction_kind::ADD,
                                at,
                                a_.constant(pool.intern(i64{1}, usize_type), usize_type),
                                usize_type),
        usize_type};
    a_.builder_.emit_store(counter, next);
    a_.emit_goto(cond_seg);
    a_.switch_to(exit);
    return {};
}

auto math::builtin_mem(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto name{syntax::builtin_name(which)};
    TRY(a_.expect_arity(args, 2, src));
    if (a_.is_comptime()) {
        const auto dest{TRY(a_.resolve_value(args[0], src))};
        const auto from{TRY(a_.resolve_value(args[1], src))};
        if (which == syntax::builtin_t::MEMSET) {
            TRY(a_.comptime_fill(dest, from, src));
        } else {
            TRY(a_.comptime_range_copy(dest, from, name, src));
        }

        return a_.void_value();
    }

    TRY(a_.require_runtime(src));
    const auto view_of{[&](ref r) -> stdx::option<mem_view> {
        const auto inst{as_inst(r)};
        const auto found{inst ? a_.mem_views_.find(*inst) : a_.mem_views_.end()};
        if (found == a_.mem_views_.end()) { return stdx::none; }
        return found->second;
    }};

    // A buffer that failed to analyze has reported why
    for (const auto arg : args) {
        if (const auto inst{as_inst(arg)}; inst && a_.failed_.contains(*inst)) {
            return stdx::err{stop::POISON};
        }
    }

    auto&      ctx{a_.comp_.ctx()};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    auto&      void_type{a_.builtin(types::type_kind::VOID_)};
    const auto dest{view_of(args[0])};
    ASSERT(dest && dest->bytes, "a memory builtin's destination was viewed with its size");
    const auto bytes{*dest->bytes};

    if (which == syntax::builtin_t::MEMSET) {
        ASSERT(dest->elem, "a `@memset` destination knows its element type");
        auto&      elem{*dest->elem};
        auto&      byte_type{ctx.get_int(8, false)};
        const auto fill_value{TRY(a_.resolve_value(args[1], src))};
        const auto typed{TRY(a_.coerce_to(fill_value, elem, src, {.what = use_site::kind::STORE}))};

        // A byte, or a known value whose bytes are all one, fills as bytes
        stdx::option<gir::value> byte;
        if (types::is_same_unqualified(elem, byte_type)) {
            byte = TRY(a_.as_runtime(typed, src));
        } else if (const auto known{a_.comptime_value(typed)}) {
            if (const auto repeated{TRY(fill_byte(*known, elem, src))}) {
                byte =
                    a_.constant(a_.comp_.constants().intern(i64{*repeated}, byte_type), byte_type);
            }
        }
        if (byte) {
            DISCARD(a_.builder_.emit_builtin_call(name, {dest->data, *byte, bytes}, void_type));
            return a_.void_value();
        }

        // Any other value is stored into each element, which LLVM vectorizes
        const auto value{TRY(a_.as_runtime(typed, src))};
        TRY(fill_each(*dest, elem, value));
        return a_.void_value();
    }

    const auto from{view_of(args[1])};
    ASSERT(from, "a memory builtin's source was viewed");
    if (dest->elem && from->elem && !types::is_same_unqualified(*dest->elem, *from->elem)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("'{}' requires matching element types; the destination "
                                           "holds '{}' but the source holds '{}'",
                                           name,
                                           ctx.type_display_name(*dest->elem),
                                           ctx.type_display_name(*from->elem)));
    }

    // Both buffers must be as long, which runtime safety checks
    if (a_.runtime_safety()) {
        const gir::value equal{
            a_.builder_.emit_binary(gir::instruction_kind::EQ, dest->count, from->count, bool_type),
            bool_type};
        TRY(a_.guard(equal,
                     which == syntax::builtin_t::MEMCPY ? gir::checks::MEMCPY_LENGTHS
                                                        : gir::checks::MEMMOVE_LENGTHS,
                     src));
    }

    DISCARD(a_.builder_.emit_builtin_call(name, {dest->data, from->data, bytes}, void_type));
    return a_.void_value();
}

} // namespace ghoti::sema::analysis
