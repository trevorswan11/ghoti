#include "comparison.hh"

#include <algorithm>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "calls.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/messages.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/type/aggregates.hh"
#include "compiler/sema/type/conversions.hh"
#include "compiler/sema/type/kinds.hh"
#include "compiler/sema/uir/uir.hh"
#include "conformance.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

namespace {

// `builtin.__ghoti_compare`'s numbering of the operators it takes
[[nodiscard]] auto compare_op_of(tag t) -> i128 {
    switch (t) {
    case tag::cmp_eq: return 0;
    case tag::cmp_ne: return 1;
    case tag::cmp_lt: return 2;
    case tag::cmp_le: return 3;
    case tag::cmp_gt: return 4;
    default:          return 5;
    }
}

[[nodiscard]] auto through_reference(sema::type& t) -> sema::type& {
    if (t.get_kind() != sema::type_kind::REFERENCE) { return t; }
    const auto pointee{sema::pointee_of(t)};
    return pointee ? *pointee : t;
}

[[nodiscard]] auto element_of(const sema::type& t) -> stdx::option<sema::type&> {
    if (const auto s{t.get_data().as_opt<sema::types::slice>()}) {
        return stdx::option<sema::type&>{s->underlying};
    }
    if (const auto a{t.get_data().as_opt<sema::types::array>()}) {
        return stdx::option<sema::type&>{a->underlying};
    }
    return stdx::none;
}

} // namespace

auto comparisons::compare_through_interfaces(tag               t,
                                             operand&          lhs,
                                             operand&          rhs,
                                             stdx::option<ref> lhs_ref,
                                             stdx::option<ref> rhs_ref,
                                             const source& src) -> result<stdx::option<operand>> {
    // A bare `.tag` naming one of a union's fields keeps comparing its tag
    const auto names_field{[&](const operand& literal_side, const operand& other) {
        const auto literal{literal_side.as_opt<enum_literal>()};
        if (!literal) { return false; }
        auto&      type{through_reference(a_.type_of(other))};
        const auto st{type.get_data().as_opt<sema::types::struct_t>()};
        const auto un{type.get_data().as_opt<sema::types::union_t>()};
        if (!st && !un) { return true; }
        return std::ranges::contains(st ? st->field_names : un->field_names,
                                     a_.literal_name(*literal));
    }};
    if (names_field(lhs, rhs) || names_field(rhs, lhs)) { return stdx::option<operand>{}; }
    const auto is_untyped{[](const operand& op) {
        return op.is<implicit_call>() || op.is<anon_init>() || op.is<enum_literal>();
    }};

    // Two lists of values compare as tuples, the right one taking the left one's type
    if (a_.is_aggregate_literal(lhs) && a_.is_aggregate_literal(rhs)) {
        lhs = TRY(a_.concrete(lhs, src));
    }

    // An untyped side, like `.of(3)` or `.{ ... }`, takes the type of the side it's compared with
    bool lhs_converted{false};
    bool rhs_converted{false};
    if (is_untyped(lhs) && !is_untyped(rhs)) {
        lhs           = TRY(a_.coerce_to(
            lhs, through_reference(a_.type_of(rhs)), src, {.what = use_site::kind::STORE}));
        lhs_converted = true;
    } else if (is_untyped(rhs) && !is_untyped(lhs)) {
        rhs           = TRY(a_.coerce_to(
            rhs, through_reference(a_.type_of(lhs)), src, {.what = use_site::kind::STORE}));
        rhs_converted = true;
    }

    // A reference compares the value it refers to, and is passed on as it is
    const operand lhs_given{lhs};
    const operand rhs_given{rhs};
    for (auto* side : {&lhs, &rhs}) {
        if (a_.type_of(*side).get_kind() == sema::type_kind::REFERENCE) {
            *side = TRY(a_.read_through_reference(*side, src));
        }
    }

    auto&      lhs_type{a_.type_of(lhs)};
    auto&      rhs_type{a_.type_of(rhs)};
    const auto kind{lhs_type.get_kind()};
    const bool aggregate{kind == sema::type_kind::STRUCT || kind == sema::type_kind::UNION};
    const auto lhs_elem{element_of(lhs_type)};
    const auto rhs_elem{element_of(rhs_type)};
    if (aggregate) {
        if (!sema::is_same_unqualified(lhs_type, rhs_type)) { return stdx::option<operand>{}; }
    } else if (!lhs_elem || !rhs_elem || !sema::is_same_unqualified(*lhs_elem, *rhs_elem)) {
        return stdx::option<operand>{};
    }

    const bool equality{t == tag::cmp_eq || t == tag::cmp_ne};
    auto&      iface{*TRY(
        a_.comp_.prelude_type(equality ? "PartialEquatable" : "PartialComparable", a_.u_, src))};
    if (!TRY(comp::conformance{a_.comp_}.implements(lhs_type, iface))) {
        auto&       named{lhs_elem ? *lhs_elem : lhs_type};
        const auto& ctx{a_.comp_.ctx()};
        const auto  iface_name{equality ? "PartialEquatable" : "PartialComparable"};

        // A tuple or anonymous struct compares when its fields do, so report the first
        if (const auto fields{sema::structural_of(lhs_type)}) {
            for (usize i{0}; i < fields->fields.size(); ++i) {
                auto& field{fields->type_at(i)};
                if (TRY(comp::conformance{a_.comp_}.implements(field, iface))) { continue; }
                const auto at_fault{fields->is_tuple
                                        ? fmt::format("element {}", i)
                                        : fmt::format("field '{}'", fields->field_names[i])};
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::OPERATOR_TYPE_MISMATCH,
                    messages::operator_mismatch(ctx, operator_spelling(t), lhs_type, rhs_type),
                    diagnostic_note{
                        .text = fmt::format("{} is a '{}', which doesn't implement `std.cmp.{}`",
                                            at_fault,
                                            ctx.type_display_name(field),
                                            iface_name),
                        .at   = stdx::none});
            }
        }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            messages::operator_mismatch(ctx, operator_spelling(t), lhs_type, rhs_type),
            diagnostic_note{.text = fmt::format("add `impl std.cmp.{} for {}`, or derive it",
                                                iface_name,
                                                ctx.type_display_name(named)),
                            .at   = stdx::none});
    }

    const auto compare{TRY(a_.comp_.prelude_decl("__ghoti_compare", a_.u_, src))};
    const auto generic{compare.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.__ghoti_compare` is a generic function");

    auto&                 u8_type{a_.comp_.ctx().get_int(8, false)};
    std::vector<call_arg> args;
    args.emplace_back(call_arg{
        .value = operand{intern_int(a_.comp_.constants(), big_int{compare_op_of(t)}, u8_type)}});
    // Each side is passed as a `&T`, borrowed where it lives so an aggregate isn't copied
    const auto borrowed{[&](const operand&    value,
                            const operand&    given,
                            stdx::option<ref> written,
                            bool              converted) -> result<operand> {
        auto& type{a_.type_of(value)};
        if (a_.type_of(given).get_kind() == sema::type_kind::REFERENCE) { return given; }
        if (written && !converted) {
            const auto stored{TRY(a_.resolve(*written, src))};
            auto&      stored_type{a_.type_of(stored)};
            if (stored_type.get_kind() == sema::type_kind::REFERENCE &&
                sema::is_same_unqualified(*sema::pointee_of(stored_type), type)) {
                return stored;
            }
            auto& ref_type{a_.comp_.ctx().get_reference(sema::types::mut::CONSTANT, type)};
            if (auto in_place{TRY(calls{a_}.borrow_argument(
                    ref_type, *written, {.what = use_site::kind::ARGUMENT}, src))}) {
                return *in_place;
            }
        }
        return calls{a_}.borrow_copy(value, type, src);
    }};
    args.emplace_back(call_arg{.value = TRY(borrowed(lhs, lhs_given, lhs_ref, lhs_converted))});
    args.emplace_back(call_arg{.value = TRY(borrowed(rhs, rhs_given, rhs_ref, rhs_converted))});
    return stdx::option<operand>{TRY(a_.call_generic(*generic->fn, std::move(args), src, src))};
}

} // namespace ghoti::sema::analysis
