#include "atomics.hh"

#include <algorithm>
#include <array>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arith.hh"
#include "gir/instruction.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

using syntax::builtin_t;

[[nodiscard]] auto is_memory_order(std::string_view name) noexcept -> bool {
    return name == "relaxed" || name == "acquire" || name == "release" || name == "acq_rel" ||
           name == "seq_cst";
}

// A total order over `MemoryOrder` (C++11 ranking)
[[nodiscard]] auto order_rank(std::string_view name) noexcept -> i32 {
    if (name == "relaxed") { return 0; }
    if (name == "acquire" || name == "release") { return 1; }
    if (name == "acq_rel") { return 2; }
    if (name == "seq_cst") { return 3; }
    return -1;
}

[[nodiscard]] auto is_rmw_op(std::string_view name) noexcept -> bool {
    static constexpr std::array names{
        "xchg", "add", "sub", "band", "nand", "bor", "bxor", "max", "min", "umax", "umin"};
    return std::ranges::contains(names, name);
}

// The operations `@atomicRmw` has for a kind of operand, none for one it only swaps
[[nodiscard]] auto rmw_ops_of(const types::type& t) noexcept -> std::string_view {
    if (t.get_kind() == types::type_kind::BOOL) { return "xchg, band, bor, bxor"; }
    if (types::is_float(t.get_kind())) { return "xchg, add, sub, max, min"; }
    if (t.get_kind() == types::type_kind::POINTER) { return "xchg"; }
    return {};
}

[[nodiscard]] auto rmw_op_fits(std::string_view op, const types::type& t) noexcept -> bool {
    const auto allowed{rmw_ops_of(t)};
    if (allowed.empty()) { return true; }
    return std::ranges::any_of(allowed | std::views::split(std::string_view{", "}),
                               [&](auto&& name) { return std::string_view{name} == op; });
}

} // namespace

auto atomics::atomic_enum_arg(builtin_t            which,
                              gsl::span<const ref> args,
                              usize                index,
                              std::string_view     prelude,
                              std::string_view     what,
                              const source&        src) -> result<atomic_choice> {
    const auto name{syntax::builtin_name(which)};
    const auto at{a_.arg_src(src, index).value_or(src)};
    auto&      type{*TRY(a_.comp_.prelude_type(prelude, a_.u_, src))};
    const auto given{TRY(a_.resolve_value(args[index], src))};
    const auto value{[&] -> result<stdx::option<ip::index>> {
        const auto scope{a_.comptime_scope()};
        return a_.comptime_value(
            TRY(a_.coerce_to(given, type, at, {.what = use_site::kind::STORE})));
    }()};
    if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
    const auto known{value ? *value : stdx::none};
    const auto variant{known ? a_.variant_name(*known) : stdx::none};
    const auto number{known ? int_of(a_.comp_.constants(), *known) : stdx::none};
    if (!variant || !number) {
        return a_.comp_.report(
            a_.u_,
            at,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' expects '{}' to be a compile-time constant", name, what));
    }

    return atomic_choice{
        .name = std::string{*variant}, .value = static_cast<u8>(*number->to_i128()), .at = at};
}

auto atomics::store_known(const operand& ptr, const operand& value, const source& src)
    -> result<void> {
    const auto memory{TRY(a_.memory_place(ptr, src))};
    if (!memory) { return a_.comp_.needs_runtime(a_.u_, src); }
    return a_.store_comptime(*memory, value, src);
}

auto atomics::rmw_result(std::string_view op,
                         types::type&     type,
                         ip::index        before,
                         ip::index        given,
                         const source&    src) -> result<operand> {
    using gir::instruction_kind;
    auto&         pool{a_.comp_.constants()};
    const operand lhs{before};
    const operand rhs{given};
    if (op == "xchg") { return rhs; }
    const auto folded{[&](binary_info info) -> result<operand> {
        const auto value{TRY(arith{a_}.fold_binary(info, type, lhs, rhs, src))};
        if (!value) { return a_.comp_.needs_runtime(a_.u_, src); }
        return *value;
    }};
    const bool is_int{types::is_integer(type.get_kind())};
    if (op == "add") { return folded({instruction_kind::ADD, op_class::ARITHMETIC, is_int}); }
    if (op == "sub") { return folded({instruction_kind::SUB, op_class::ARITHMETIC, is_int}); }
    if (op == "bor") { return folded({instruction_kind::OR, op_class::BITWISE}); }
    if (op == "bxor") { return folded({instruction_kind::XOR, op_class::BITWISE}); }
    if (op == "band" || op == "nand") {
        const auto both{TRY(folded({instruction_kind::AND, op_class::BITWISE}))};
        if (op == "band") { return both; }
        const auto inverted{arith{a_}.fold_unary(tag::bit_not, both, type)};
        if (!inverted) { return a_.comp_.needs_runtime(a_.u_, src); }
        return *inverted;
    }

    // `max` and `min` order as the type does, `umax` and `umin` by the bits read unsigned
    const bool  wants_max{op == "max" || op == "umax"};
    const auto& lv{pool.value_at(before)};
    const auto& rv{pool.value_at(given)};
    if (const auto lf{lv.data.as_opt<f128>()}) {
        const auto rf{rv.data.as_opt<f128>()};
        ASSERT(rf, "both operands take the float type of the location");
        // A NaN loses to a number, as `fmax` and `fmin` have it
        if (*lf != *lf) { return rhs; }
        if (*rf != *rf) { return lhs; }
        return (wants_max ? *lf < *rf : *rf < *lf) ? rhs : lhs;
    }

    const auto l{int_of(lv)};
    const auto r{int_of(rv)};
    if (!l || !r) { return a_.comp_.needs_runtime(a_.u_, src); }
    const bool by_bits{op == "umax" || op == "umin"};
    const u64  bits{a_.domain_of(type).bits};
    const auto left{by_bits ? wrap_int(*l, bits, false) : *l};
    const auto right{by_bits ? wrap_int(*r, bits, false) : *r};
    return (wants_max ? left < right : right < left) ? rhs : lhs;
}

auto atomics::builtin_atomic(builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto name{syntax::builtin_name(which)};
    auto&      ctx{a_.comp_.ctx()};
    const auto display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    const auto fail{[&](const source& at, std::string message) -> stdx::err<stop> {
        return a_.comp_.report(a_.u_, at, sema::error::TYPE_MISMATCH, std::move(message));
    }};
    const auto arity{[&] -> usize {
        switch (which) {
        case builtin_t::FENCE:          return 1;
        case builtin_t::ATOMIC_RMW:     return 5;
        case builtin_t::CMPXCHG_WEAK:
        case builtin_t::CMPXCHG_STRONG: return 7;
        default:                        return 3;
        }
    }()};
    // `T` may be left out, since it's the pointee of `ptr`, and the arguments after it move up one
    const bool names_type{which != builtin_t::FENCE && which != builtin_t::ATOMIC_STORE};
    // A call one short whose first argument is a type is still missing an argument
    const auto first_is_type{[&] -> result<bool> {
        if (args.empty()) { return false; }
        const auto first{TRY(a_.resolve(args.front(), src))};
        const auto known{a_.comptime_value(first)};
        return known && a_.comp_.constants().is_type(*known);
    }};
    const bool omits_type{names_type && args.size() + 1 == arity && !TRY(first_is_type())};
    if (!omits_type) { TRY(a_.expect_arity(args, arity, src)); }
    const usize skip{omits_type ? 1UZ : 0UZ};
    auto&       void_type{a_.builtin(types::type_kind::VOID_)};
    const auto  order_arg{[&](usize i, std::string_view what) {
        return atomic_enum_arg(which, args, i - skip, "MemoryOrder", what, src);
    }};

    if (which == builtin_t::FENCE) {
        const auto order{TRY(order_arg(0, "order"))};
        if (!is_memory_order(order.name)) {
            return fail(order.at,
                        fmt::format("'{}' cannot use memory order '{}'; a fence accepts relaxed, "
                                    "acquire, release, acq_rel, or seq_cst",
                                    name,
                                    order.name));
        }

        TRY(a_.require_runtime(src));
        DISCARD(a_.builder_.emit_builtin_call(name, {}, void_type, stdx::none, order.value));
        return a_.void_value();
    }

    // `@atomicStore` names no `T`, which is the pointee of its `ptr`
    const bool                 has_type{names_type && !omits_type};
    const usize                ptr_i{has_type ? 1UZ : 0UZ};
    const auto                 ptr_at{a_.arg_src(src, ptr_i).value_or(src)};
    stdx::option<types::type&> named;
    if (has_type) { named.emplace(*TRY(a_.resolve_type(args[0], src))); }
    const auto ptr{TRY(a_.resolve_value(args[ptr_i], src))};
    auto&      ptr_type{a_.type_of(ptr)};
    const auto pointer{ptr_type.get_data().as_opt<types::pointer>()};
    if (!pointer) {
        return fail(ptr_at,
                    fmt::format("'{}' expects 'ptr' to be a pointer ('^T' / '^mut T'); found '{}'",
                                name,
                                display(ptr_type)));
    }

    auto& t{named ? *named : pointer->underlying};
    if (which != builtin_t::ATOMIC_LOAD && ptr_type.is_constant()) {
        return fail(ptr_at,
                    fmt::format("'{}' expects 'ptr' to point to a mutable location ('^mut {}'); "
                                "found '{}'",
                                name,
                                display(t),
                                display(ptr_type)));
    }

    if (!types::is_same_unqualified(pointer->underlying, t)) {
        return fail(ptr_at,
                    fmt::format("'{}' expects 'ptr' to point to '{}'; found '{}'",
                                name,
                                display(t),
                                display(ptr_type)));
    }

    // Only the widths the target can access atomically
    const auto width{[&] -> stdx::option<u32> {
        switch (t.get_kind()) {
        case types::type_kind::INT:
        case types::type_kind::ISIZE:
        case types::type_kind::USIZE:   return a_.domain_of(t).bits;
        case types::type_kind::POINTER: return a_.comp_.ptr_bits();
        case types::type_kind::BOOL:    return 8U;
        default:
            if (const auto format{types::float_format_of(t)}) {
                return format_info(*format).storage_bits;
            }
            return stdx::none;
        }
    }()};
    const auto arch{ctx.target_info.facts.arch};
    const bool wide_ok{arch == "x86_64" || arch == "aarch64"};
    if (!width || (*width != 8 && *width != 16 && *width != 32 && *width != 64 &&
                   (*width != 128 || !wide_ok))) {
        return fail(ptr_at,
                    fmt::format("'{}' operand type '{}' has no native atomic width on this target; "
                                "8/16/32/64 bits are always supported, 128 only on x86_64/aarch64",
                                name,
                                display(t)));
    }

    // Every value operand is a `T`, an untyped number taking it
    const auto operand_as_t{[&](usize written, std::string_view what) -> result<operand> {
        const auto  i{written - skip};
        const auto  at{a_.arg_src(src, i).value_or(src)};
        const auto  given{TRY(a_.resolve_value(args[i], src))};
        const auto& from{a_.type_of(given)};
        if (const auto known{a_.comptime_value(given)};
            known && a_.comp_.constants().is_type(*known)) {
            return a_.comp_.report(
                a_.u_,
                at,
                sema::error::TYPE_USED_AS_VALUE,
                fmt::format("'{}' expects '{}' to be a value, but was given a type", name, what));
        }

        const bool fits{
            types::is_same_unqualified(from, t) ||
            (from.get_kind() == types::type_kind::COMPTIME_INT &&
             types::is_integer(t.get_kind())) ||
            (from.get_kind() == types::type_kind::COMPTIME_FLOAT && types::is_float(t.get_kind()))};
        if (!fits) {
            return fail(at,
                        fmt::format("'{}' expects '{}' to be '{}'; found '{}'",
                                    name,
                                    what,
                                    display(t),
                                    display(from)));
        }

        return a_.coerce_to(given, t, at, {.what = use_site::kind::STORE});
    }};
    // Compile-time code has one thread, so an atomic access is the plain one
    const auto known{[&](const operand& value) { return a_.require_comptime(value, src); }};

    switch (which) {
    case builtin_t::ATOMIC_LOAD: {
        const auto order{TRY(order_arg(2, "order"))};
        if (order.name != "relaxed" && order.name != "acquire" && order.name != "seq_cst") {
            return fail(order.at,
                        fmt::format("'{}' cannot use memory order '{}'; loads accept relaxed, "
                                    "acquire, or seq_cst",
                                    name,
                                    order.name));
        }

        if (a_.is_comptime()) { return a_.read_through_pointer(ptr, src); }
        const auto address{TRY(a_.as_runtime(ptr, src))};
        const auto loaded{
            a_.builder_.emit_builtin_call(name, {address}, t, stdx::none, order.value)};
        return operand{gir::value{*loaded, t}};
    }
    case builtin_t::ATOMIC_STORE: {
        const auto stored{TRY(operand_as_t(1, "val"))};
        const auto order{TRY(order_arg(2, "order"))};
        if (order.name != "relaxed" && order.name != "release" && order.name != "seq_cst") {
            return fail(order.at,
                        fmt::format("'{}' cannot use memory order '{}'; stores accept relaxed, "
                                    "release, or seq_cst",
                                    name,
                                    order.name));
        }

        if (a_.is_comptime()) {
            TRY(store_known(ptr, stored, src));
            return a_.void_value();
        }
        const auto address{TRY(a_.as_runtime(ptr, src))};
        DISCARD(a_.builder_.emit_builtin_call(
            name, {address, TRY(a_.as_runtime(stored, src))}, void_type, stdx::none, order.value));
        return a_.void_value();
    }
    case builtin_t::ATOMIC_RMW: {
        const auto op{TRY(atomic_enum_arg(which, args, 2 - skip, "AtomicRmwOp", "op", src))};
        if (!is_rmw_op(op.name)) {
            return fail(op.at,
                        fmt::format("'{}' has no atomic RMW operation named '{}'", name, op.name));
        }
        if (!rmw_op_fits(op.name, t)) {
            return fail(op.at,
                        fmt::format("'{}' has no '{}' for '{}', which takes {}",
                                    name,
                                    op.name,
                                    display(t),
                                    rmw_ops_of(t)));
        }

        const auto operand_value{TRY(operand_as_t(3, "val"))};
        const auto order{TRY(order_arg(4, "order"))};
        if (!is_memory_order(order.name)) {
            return fail(order.at,
                        fmt::format("'{}' cannot use memory order '{}'", name, order.name));
        }

        if (a_.is_comptime()) {
            const auto before{TRY(a_.read_through_pointer(ptr, src))};
            const auto after{
                TRY(rmw_result(op.name, t, TRY(known(before)), TRY(known(operand_value)), src))};
            TRY(store_known(ptr, after, src));
            return before;
        }
        const auto address{TRY(a_.as_runtime(ptr, src))};
        const auto old{a_.builder_.emit_builtin_call(
            name, {address, TRY(a_.as_runtime(operand_value, src))}, t, op.value, order.value)};
        return operand{gir::value{*old, t}};
    }
    default: break;
    }

    // `@cmpxchgWeak` and `@cmpxchgStrong` write the value they found through `out`
    const auto expected{TRY(operand_as_t(2, "expected"))};
    const auto desired{TRY(operand_as_t(3, "new"))};
    const auto success{TRY(order_arg(4, "succ_order"))};
    if (!is_memory_order(success.name)) {
        return fail(success.at,
                    fmt::format("'{}' cannot use success memory order '{}'", name, success.name));
    }

    const auto failure{TRY(order_arg(5, "fail_order"))};
    if (failure.name == "release" || failure.name == "acq_rel") {
        return fail(failure.at,
                    fmt::format("'{}' cannot use failure memory order '{}'; 'fail_order' may not "
                                "be release or acq_rel",
                                name,
                                failure.name));
    }

    if (!is_memory_order(failure.name) || order_rank(failure.name) > order_rank(success.name)) {
        return fail(failure.at,
                    fmt::format("'{}' failure memory order '{}' may not be stronger than its "
                                "success order '{}'",
                                name,
                                failure.name,
                                success.name));
    }

    const auto  out_at{a_.arg_src(src, 6 - skip).value_or(src)};
    const auto  out{TRY(a_.resolve_value(args[6 - skip], src))};
    const auto& out_type{a_.type_of(out)};
    const auto  out_pointee{types::pointee_of(out_type)};
    if (!out_pointee || out_type.is_constant() || !types::is_same_unqualified(*out_pointee, t)) {
        return fail(out_at,
                    fmt::format("'{}' expects its 'out' argument to be a '&mut {}' result "
                                "reference; found '{}'",
                                name,
                                display(t),
                                display(out_type)));
    }

    auto& bool_type{a_.builtin(types::type_kind::BOOL)};
    if (a_.is_comptime()) {
        // The weak form has nothing to fail on but a difference
        const auto found{TRY(a_.read_through_pointer(ptr, src))};
        const bool same{TRY(known(found)) == TRY(known(expected))};
        if (same) { TRY(store_known(ptr, desired, src)); }
        TRY(store_known(out, found, src));
        return operand{a_.comp_.constants().intern(same, bool_type)};
    }
    const auto address{TRY(a_.as_runtime(ptr, src))};
    const auto out_address{TRY(a_.as_runtime(out, src))};
    const auto swapped{a_.builder_.emit_builtin_call(
        name,
        {address, TRY(a_.as_runtime(expected, src)), TRY(a_.as_runtime(desired, src)), out_address},
        bool_type,
        stdx::none,
        success.value,
        failure.value)};
    return operand{gir::value{*swapped, bool_type}};
}

} // namespace ghoti::sema::analysis
