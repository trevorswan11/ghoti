#include <algorithm>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/messages.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/big_int.hh"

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

auto analyzer::compare_through_interfaces(tag t, operand& lhs, operand& rhs, const source& src)
    -> result<stdx::option<operand>> {
    // A bare `.tag` naming one of a union's fields keeps comparing its tag, as the operator did
    // before. Any other `.name` is a declaration of the type, like `.empty`, and that value.
    const auto names_field{[&](const operand& literal_side, const operand& other) {
        const auto literal{literal_side.as_opt<enum_literal>()};
        if (!literal) { return false; }
        auto&      type{through_reference(type_of(other))};
        const auto st{type.get_data().as_opt<sema::types::struct_t>()};
        const auto un{type.get_data().as_opt<sema::types::union_t>()};
        if (!st && !un) { return true; }
        return std::ranges::contains(st ? st->field_names : un->field_names,
                                     literal_name(*literal));
    }};
    if (names_field(lhs, rhs) || names_field(rhs, lhs)) { return stdx::option<operand>{}; }
    const auto is_untyped{[](const operand& op) {
        return op.is<implicit_call>() || op.is<anon_init>() || op.is<enum_literal>();
    }};

    // An untyped side, like `.of(3)` or `.{ ... }`, takes the type of the side it's compared with
    if (is_untyped(lhs) && !is_untyped(rhs)) {
        lhs = TRY(
            coerce_to(lhs, through_reference(type_of(rhs)), src, {.what = use_site::kind::STORE}));
    } else if (is_untyped(rhs) && !is_untyped(lhs)) {
        rhs = TRY(
            coerce_to(rhs, through_reference(type_of(lhs)), src, {.what = use_site::kind::STORE}));
    }

    // A reference compares the value it refers to
    for (auto* side : {&lhs, &rhs}) {
        if (type_of(*side).get_kind() == sema::type_kind::REFERENCE) {
            *side = TRY(read_through_reference(*side, src));
        }
    }

    auto&      lhs_type{type_of(lhs)};
    auto&      rhs_type{type_of(rhs)};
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
    auto&      iface{
        *TRY(comp_.prelude_type(equality ? "PartialEquatable" : "PartialComparable", u_, src))};
    if (!TRY(comp_.implements(lhs_type, iface))) {
        auto&       named{lhs_elem ? *lhs_elem : lhs_type};
        const auto& ctx{comp_.ctx()};
        return comp_.report(
            u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            messages::operator_mismatch(ctx, operator_spelling(t), lhs_type, rhs_type),
            diagnostic_note{.text = fmt::format("add `impl std.cmp.{} for {}`, or derive it",
                                                equality ? "PartialEquatable" : "PartialComparable",
                                                ctx.type_display_name(named)),
                            .at   = stdx::none});
    }

    const auto compare{TRY(comp_.prelude_decl("__ghoti_compare", u_, src))};
    const auto generic{compare.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.__ghoti_compare` is a generic function");

    auto&                 u8_type{comp_.ctx().get_int(8, false)};
    std::vector<call_arg> args;
    args.emplace_back(call_arg{
        .value = operand{intern_int(comp_.constants(), big_int{compare_op_of(t)}, u8_type)}});
    args.emplace_back(call_arg{.value = lhs});
    args.emplace_back(call_arg{.value = rhs});
    return stdx::option<operand>{TRY(call_generic(*generic->fn, std::move(args), src, src))};
}

} // namespace ghoti::sema::analysis
