#include "operators.hh"

#include <algorithm>
#include <array>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "bounded_bodies.hh"
#include "calls.hh"
#include "drops.hh"
#include "impls.hh"
#include "index.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto through_reference(types::type& t) -> types::type& {
    if (t.get_kind() != types::type_kind::REFERENCE) { return t; }
    const auto pointee{types::pointee_of(t)};
    return pointee ? *pointee : t;
}

// Whether a type is one a program declares, which no operator has a meaning of its own for
[[nodiscard]] auto is_declared(types::type& t) -> bool {
    const auto kind{through_reference(t).get_kind()};
    return kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
           kind == types::type_kind::ENUM;
}

} // namespace

auto operators::backing_of(tag t) noexcept -> stdx::option<backing> {
    const auto binary_backing{[](std::string_view iface,
                                 std::string_view method,
                                 std::string_view assign_iface,
                                 std::string_view assign_method) {
        return backing{.iface         = iface,
                       .method        = method,
                       .assign_iface  = assign_iface,
                       .assign_method = assign_method};
    }};
    switch (t) {
    case tag::add:     return binary_backing("Add", "add", "AddAssign", "add_assign");
    case tag::sub:     return binary_backing("Sub", "sub", "SubAssign", "sub_assign");
    case tag::mul:     return binary_backing("Mul", "mul", "MulAssign", "mul_assign");
    case tag::div:     return binary_backing("Div", "div", "DivAssign", "div_assign");
    case tag::mod:     return binary_backing("Rem", "rem", "RemAssign", "rem_assign");
    case tag::bit_and: return binary_backing("BitAnd", "bit_and", "BitAndAssign", "bit_and_assign");
    case tag::bit_or:  return binary_backing("BitOr", "bit_or", "BitOrAssign", "bit_or_assign");
    case tag::bit_xor: return binary_backing("BitXor", "bit_xor", "BitXorAssign", "bit_xor_assign");
    case tag::shl:     return binary_backing("Shl", "shl", "ShlAssign", "shl_assign");
    case tag::shr:     return binary_backing("Shr", "shr", "ShrAssign", "shr_assign");
    case tag::neg:     return backing{.iface = "Neg", .method = "neg"};
    case tag::bit_not: return backing{.iface = "BitNot", .method = "bit_not"};
    default:           return stdx::none;
    }
}

auto operators::is_operator(compilation& c, const types::type& iface) -> bool {
    const auto n{c.nominal_of(iface)};
    if (!n || !c.is_prelude_source(*n->owner)) { return false; }
    const auto decl{n->creator ? stdx::option<decl_id>{n->creator->decl} : n->declaring_decl};
    if (!decl) { return false; }
    const auto& m{*n->owner->uir};
    const auto  name{m.string(m.decl_at(*decl).name)};
    using enum tag;
    constexpr std::array DEFINED{
        add, sub, mul, div, mod, bit_and, bit_or, bit_xor, shl, shr, neg, bit_not};
    return std::ranges::any_of(DEFINED, [&](tag t) {
        const auto by{*backing_of(t)};
        return name == by.iface || (!by.is_unary() && name == by.assign_iface);
    });
}

auto operators::plain_of(tag t) noexcept -> tag {
    switch (t) {
    case tag::add_wrap:
    case tag::add_sat:  return tag::add;
    case tag::sub_wrap:
    case tag::sub_sat:  return tag::sub;
    case tag::mul_wrap:
    case tag::mul_sat:  return tag::mul;
    case tag::shl_wrap:
    case tag::shl_sat:  return tag::shl;
    case tag::neg_wrap: return tag::neg;
    default:            return t;
    }
}

auto operators::target_of(inst_id inst) const -> stdx::option<ref> {
    const auto& m{a_.mod()};
    const auto  node{m.src_of(inst).as_opt<ast::node_id>()};
    if (!node || !node->is<ast::assignment_expr>()) { return stdx::none; }
    const auto current{m.data_of(inst).bin.lhs};
    const auto read{as_inst(current)};
    const bool loads{read && m.tag_of(*read) == tag::load && same_node(m.src_of(*read), *node)};
    return loads ? m.data_of(*read).un.operand : current;
}

auto operators::overlap_of(ref a, ref b) const -> overlaps {
    const drops places{a_};
    const auto [from, path]{places.part_of(a)};
    const auto [other, beside]{places.part_of(b)};
    // Steps through an index that isn't known, or a pointer, end the path early
    if (from && from == other) {
        const auto shared{std::min(path.size(), beside.size())};
        const bool agree{
            std::ranges::equal(gsl::span{path}.first(shared), gsl::span{beside}.first(shared))};
        return agree ? overlaps::ALWAYS : overlaps::NEVER;
    }
    // One index may be the other, whatever they are written as
    const auto& m{a_.mod()};
    const auto  held_in{[&](ref part) {
        auto at{as_inst(part)};
        while (at) {
            const auto t{m.tag_of(*at)};
            if (t == tag::load || t == tag::deref) {
                at = as_inst(m.data_of(*at).un.operand);
            } else if (t == tag::elem_val) {
                at = as_inst(m.data_of(*at).bin.lhs);
            } else if (t == tag::elem_ptr || t == tag::field_ptr || t == tag::field_val) {
                at = as_inst(*a_.record(*at).ref_field());
            } else {
                break;
            }
        }
        return at;
    }};
    const auto  root{held_in(a)};
    return root && root == held_in(b) ? overlaps::MAYBE : overlaps::NEVER;
}

auto operators::spelled(inst_id inst, tag t) const -> std::string {
    return fmt::format("{}{}", operator_spelling(t), target_of(inst) ? "=" : "");
}

auto operators::awaits_type(const operand& value) const -> bool {
    return a_.awaits_type(value) || value.is<merge_ref>() ||
           types::is_comptime_numeric(a_.type_of(value).get_kind());
}

auto operators::interface_for(std::string_view           iface,
                              stdx::option<types::type&> rhs,
                              const source& src) -> result<gsl::not_null<types::type*>> {
    if (!rhs) { return a_.comp_.prelude_type(iface, a_.u_, src); }
    const auto made{TRY(a_.comp_.prelude_decl(iface, a_.u_, src))};
    const auto ctor{made.as_opt<generic_ref>()};
    ASSERT(ctor, "a binary operator's interface is a type constructor");
    const auto scope{a_.comptime_scope()};
    const auto outer{std::exchange(a_.calling_, stdx::none)};
    const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
    const auto type{TRY(a_.call_generic(
        *ctor->fn, {call_arg{.value = operand{a_.interned_type(*rhs)}}}, src, src))};
    return a_.denoted_type(type, src);
}

auto operators::rights_of(types::type& lhs, const backing& by, const source& src)
    -> result<std::vector<gsl::not_null<types::type*>>> {
    comp::impls                              impls{a_.comp_};
    std::vector<gsl::not_null<types::type*>> found;
    for (const auto iface : TRY(impls.impl_interfaces(lhs))) {
        if (!TRY(backs(*iface, by, src)) || !TRY(impls.impl_for(lhs, *iface))) { continue; }
        if (const auto right{right_of(*iface)}) { found.emplace_back(right.raw()); }
    }
    return found;
}

auto operators::backs(const types::type& iface, const backing& by, const source& src)
    -> result<bool> {
    const auto n{a_.comp_.nominal_of(iface)};
    if (!n) { return false; }
    if (by.is_unary()) { return TRY(a_.comp_.prelude_type(by.iface, a_.u_, src)).get() == &iface; }
    const auto made{TRY(a_.comp_.prelude_decl(by.iface, a_.u_, src))};
    const auto ctor{made.as_opt<generic_ref>()};
    ASSERT(ctor, "a binary operator's interface is a type constructor");
    return n->creator && n->creator->owner == ctor->fn->owner && n->creator->decl == ctor->fn->decl;
}

auto operators::right_of(const types::type& iface) -> stdx::option<types::type&> {
    const auto n{a_.comp_.nominal_of(iface)};
    if (!n || !n->creator) { return stdx::none; }
    const auto& given{n->creator->bindings.front().value};
    if (!given || !a_.comp_.constants().is_type(*given)) { return stdx::none; }
    return a_.comp_.constants().type_at(*given);
}

auto operators::promised(inst_id                      inst,
                         tag                          t,
                         const operand&               lhs,
                         stdx::option<const operand&> rhs,
                         const source&                src) -> result<stdx::option<operand>> {
    const auto by{backing_of(t)};
    if (!by || awaits_type(lhs)) { return stdx::option<operand>{}; }
    if (target_of(inst)) {
        // A bound that changes `a` in place comes first, as an impl does
        if (TRY(promised_by(inst, t, by->assigning(), lhs, rhs, src))) {
            a_.assigned_in_place_.insert(inst);
            return stdx::option<operand>{a_.void_value()};
        }
    }
    return promised_by(inst, t, *by, lhs, rhs, src);
}

auto operators::promised_by(inst_id                      inst,
                            tag                          t,
                            const backing&               by,
                            const operand&               lhs,
                            stdx::option<const operand&> rhs,
                            const source&                src) -> result<stdx::option<operand>> {
    auto& left{through_reference(a_.type_of(lhs))};

    // What the bounds say of the left side, which one that binds `Output` says the most of
    std::vector<gsl::not_null<types::type*>> bounds;
    if (const auto info{comp::bounded_bodies{a_.comp_}.stand_in_of(left)}) {
        bounds = info->bounds;
    }
    for (const auto iface : comp::bounded_bodies{a_.comp_}.facts_of(left)) {
        bounds.emplace_back(iface);
    }
    std::vector<gsl::not_null<types::type*>> rights;
    for (const auto bound : bounds) {
        auto& iface{types::bound_interface(*bound)};
        if (!TRY(backs(iface, by, src))) { continue; }
        auto& right{by.is_unary() ? iface : *right_of(iface)};
        if (!std::ranges::contains(rights, gsl::not_null{&right})) { rights.emplace_back(&right); }
    }
    if (rights.empty()) { return stdx::option<operand>{}; }

    stdx::option<types::type&> taken;
    if (by.is_unary()) {
        taken = *rights.front();
    } else if (!awaits_type(*rhs)) {
        auto&      given{through_reference(a_.type_of(*rhs))};
        const auto exact{std::ranges::find_if(
            rights, [&](const auto type) { return types::is_same_unqualified(*type, given); })};
        if (exact != rights.end()) { taken = **exact; }
    }
    if (!taken) { taken = TRY(pick(t, *rhs, rights, src)); }
    if (!taken) { return stdx::option<operand>{}; }

    // Both sides are only borrowed, as the impl's method has them
    {
        const auto& d{a_.mod().data_of(inst)};
        const auto  outer{std::exchange(a_.calling_, inst)};
        const auto  restore{gsl::finally([&] { a_.calling_ = outer; })};
        a_.note_borrowed_argument(by.is_unary() ? d.un.operand : d.bin.lhs);
        if (!by.is_unary()) { a_.note_borrowed_argument(d.bin.rhs); }
    }
    TRY(a_.require_runtime(src));
    for (const auto bound : bounds) {
        const auto binding{bound->get_data().as_opt<types::bound_t>()};
        if (!binding || !TRY(backs(binding->interface, by, src))) { continue; }
        if (!by.is_unary() && right_of(binding->interface).raw() != taken.raw()) { continue; }
        const auto output{index_of(binding->names, "Output")};
        if (!output) { continue; }
        return stdx::option<operand>{bounded_bodies{a_}.opaque_value(*binding->types[*output])};
    }
    // Changing the left side in place gives nothing
    if (by.iface == by.assign_iface) { return stdx::option<operand>{a_.void_value()}; }
    // One that doesn't bind `Output` leaves the result's type to each call
    return stdx::err{stop::POISON};
}

auto operators::bound_needed(tag t, types::type& lhs, stdx::option<types::type&> rhs) const
    -> std::string {
    const auto by{backing_of(t)};
    if (!by) { return {}; }
    const auto& ctx{a_.comp_.ctx()};
    const auto  left{ctx.type_display_name(lhs)};
    if (by->is_unary()) { return fmt::format("{}(Output = {})", by->iface, left); }
    return fmt::format(
        "{}({})(Output = {})", by->iface, rhs ? ctx.type_display_name(*rhs) : left, left);
}

auto operators::pick(tag                                             t,
                     const operand&                                  value,
                     const std::vector<gsl::not_null<types::type*>>& among,
                     const source& src) -> result<stdx::option<types::type&>> {
    const auto fitting{TRY(method_sets{a_}.best_lent(value, among, src))};
    if (fitting.empty()) { return stdx::option<types::type&>{}; }
    if (fitting.size() == 1) { return stdx::option<types::type&>{*fitting.front()}; }

    const auto&              ctx{a_.comp_.ctx()};
    std::vector<std::string> named;
    for (const auto type : fitting) {
        named.emplace_back(fmt::format("'{}'", ctx.type_display_name(*type)));
    }
    const bool number{types::is_comptime_numeric(a_.type_of(value).get_kind()) &&
                      types::is_numeric(fitting.front()->get_kind())};
    const auto first{ctx.type_display_name(*fitting.front())};
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::OPERATOR_TYPE_MISMATCH,
        fmt::format("`{}` takes this literal as {}; {}",
                    operator_spelling(t),
                    fmt::join(named, " or "),
                    number ? fmt::format("give it a type with a suffix, as `2{}` does", first)
                           : fmt::format("give it a type with `@as({}, ...)`", first)));
}

auto operators::choose(tag            t,
                       const backing& by,
                       const operand& lhs,
                       const operand& rhs,
                       const source&  src) -> result<stdx::option<chosen>> {
    comp::impls impls{a_.comp_};
    const auto  made{[&](types::type& left, types::type& right) -> result<stdx::option<chosen>> {
        const auto iface{TRY(interface_for(by.iface, right, src))};
        const auto applied{TRY(impls.impl_for(left, *iface))};
        if (!applied) { return stdx::option<chosen>{}; }
        return stdx::option<chosen>{chosen{.applied = applied.raw(), .lhs = &left, .rhs = &right}};
    }};

    auto& right{through_reference(a_.type_of(rhs))};
    if (!awaits_type(lhs)) {
        auto& left{through_reference(a_.type_of(lhs))};
        if (!awaits_type(rhs)) {
            if (const auto exact{TRY(made(left, right))}) { return exact; }
        }
        // Another type converts as a method's argument does, and a literal takes the one it fits
        const auto taken{TRY(pick(t, rhs, TRY(rights_of(left, by, src)), src))};
        return taken ? made(left, *taken) : result<stdx::option<chosen>>{stdx::none};
    }
    if (awaits_type(rhs)) { return stdx::option<chosen>{}; }

    // A literal on the left is of the type whose impl takes the right side
    auto& iface{*TRY(interface_for(by.iface, right, src))};
    auto  lefts{TRY(impls.targets_of(iface))};
    if (!std::ranges::contains(lefts, gsl::not_null{&right})) { lefts.emplace_back(&right); }
    std::vector<gsl::not_null<types::type*>> holding;
    for (const auto left : lefts) {
        if (TRY(impls.impl_for(*left, iface))) { holding.emplace_back(left); }
    }
    const auto taken{TRY(pick(t, lhs, holding, src))};
    return taken ? made(*taken, right) : result<stdx::option<chosen>>{stdx::none};
}

auto operators::call(inst_id              inst,
                     impl_instance&       applied,
                     std::string_view     method,
                     std::vector<operand> args,
                     const source&        src) -> result<operand> {
    // The operator is where the method it calls is found from
    const auto member{TRY(comp::impls{a_.comp_}.impl_member(applied, method, src))};
    if (const auto fn{member ? member->as_opt<function_ref>() : stdx::none}) {
        lsp_index{a_}.note_method(src, *fn->fn);
    }
    a_.operator_calls_.insert(inst);
    a_.receiver_uses_.insert_or_assign(inst, ast::type_modifier::modifier::REF);
    return unwrap{a_}.call_impl_method(applied, method, std::move(args), src);
}

auto operators::lend(const side& given, types::type& type, const source& src) -> result<operand> {
    auto& held{a_.type_of(given.value)};
    if (types::is_same_unqualified(through_reference(held), type)) {
        return calls{a_}.borrow_side(given.value, given.written, src);
    }
    const auto converted{
        TRY(a_.coerce_to(given.value, type, src, {.what = use_site::kind::ARGUMENT}))};
    return calls{a_}.borrow_copy(converted, type, src);
}

auto operators::assign(inst_id        inst,
                       tag            t,
                       const backing& by,
                       const operand& lhs,
                       const operand& rhs,
                       const source&  src) -> result<stdx::option<operand>> {
    const auto target{target_of(inst)};
    if (!target || awaits_type(lhs)) { return stdx::option<operand>{}; }
    // A packed field has no address to change it at, so it is read, computed and stored
    const bool as_bits{TRY(calls{a_}.reads_bits(a_.mod().data_of(inst).bin.lhs, src))};
    if (as_bits && TRY(choose(t, by, lhs, rhs, src))) { return stdx::option<operand>{}; }
    const auto found{TRY(choose(t, by.assigning(), lhs, rhs, src))};
    if (!found) { return stdx::option<operand>{}; }

    // `a += a` reads what it is changing, so the right side is a copy made first
    const auto given{a_.mod().data_of(inst).bin.rhs};
    const auto overlap{overlap_of(*target, given)};
    const auto given_inst{as_inst(given)};
    const auto saved{overlap != overlaps::NEVER && given_inst
                         ? stdx::option<operand>{a_.values_.at(*given_inst)}
                         : stdx::none};
    if (saved) {
        const auto& ctx{a_.comp_.ctx()};
        const bool  moves{types::is_move_only(ctx.move_only_types, *found->rhs)};
        if (moves && overlap == overlaps::ALWAYS) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::MOVE_ONLY_COPY,
                fmt::format("`{}` changes its left side while it reads the right one, which is in "
                            "the same variable; '{}' is move-only, so it isn't copied first",
                            spelled(inst, t),
                            ctx.type_display_name(*found->rhs)));
        }
        if (!moves) {
            const bool behind{a_.type_of(rhs).get_kind() == types::type_kind::REFERENCE};
            const auto value{behind ? TRY(a_.read_through_reference(rhs, src)) : rhs};
            auto       copied{TRY(calls{a_}.borrow_copy(value, *found->rhs, src))};
            a_.values_.insert_or_assign(*given_inst, std::move(copied));
        }
    }
    const auto restore{gsl::finally([&] {
        if (saved) { a_.values_.insert_or_assign(*given_inst, *saved); }
    })};

    // A reference is one value on both sides, so the copy can't stand for the left one too
    if (saved && as_inst(*target) == given_inst &&
        a_.type_of(*saved).get_kind() == types::type_kind::REFERENCE) {
        using enum ast::type_modifier::modifier;
        TRY(a_.check_receiver_writes(MUT_REF, a_.type_of(*saved), src));
        const auto outer{std::exchange(a_.calling_, inst)};
        const auto resume{gsl::finally([&] { a_.calling_ = outer; })};
        a_.note_borrowed_argument(given);
        a_.assigned_in_place_.insert(inst);
        const auto done{TRY(call(
            inst, *found->applied, by.assign_method, {*saved, a_.values_.at(*given_inst)}, src))};
        a_.receiver_uses_.insert_or_assign(inst, MUT_REF);
        return stdx::option<operand>{done};
    }

    const auto outer{std::exchange(a_.calling_, inst)};
    const auto resume{gsl::finally([&] { a_.calling_ = outer; })};
    a_.operator_calls_.insert(inst);
    a_.assigned_in_place_.insert(inst);
    a_.note_borrowed_argument(a_.mod().data_of(inst).bin.lhs);
    a_.note_borrowed_argument(given);
    const std::array         args{given};
    const std::array<u32, 1> no_packs{};
    auto&                    iface{*found->applied->interface};
    return stdx::option<operand>{
        TRY(a_.call_method(*found->lhs, *target, by.assign_method, args, no_packs, src, iface))};
}

auto operators::check_assigned(tag t, const backing& by, const chosen& found, const source& src)
    -> result<void> {
    const auto output{TRY(unwrap{a_}.associated_type(*found.applied, "Output", src))};
    if (!output || types::is_same_unqualified(*output, *found.lhs)) { return {}; }
    const auto& ctx{a_.comp_.ctx()};
    const auto  left{ctx.type_display_name(*found.lhs)};
    const auto  right{ctx.type_display_name(*found.rhs)};
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::OPERATOR_TYPE_MISMATCH,
        fmt::format("Operator '{0}=' can't store what `{0}` gives: '{1}' {0} '{2}' is a '{3}', "
                    "not a '{1}'",
                    operator_spelling(t),
                    left,
                    right,
                    ctx.type_display_name(*output)),
        diagnostic_note{.text =
                            fmt::format("add `impl std.ops.{}({}) for {}` to change it in place",
                                        by.assign_iface,
                                        right,
                                        left),
                        .at = stdx::none});
}

auto operators::binary(inst_id        inst,
                       tag            t,
                       const operand& lhs,
                       const operand& rhs,
                       const source&  src) -> result<stdx::option<operand>> {
    auto& left{a_.type_of(lhs)};
    auto& right{a_.type_of(rhs)};
    if (left.is_poison() || right.is_poison()) { return stdx::err{stop::POISON}; }
    const auto by{backing_of(plain_of(t))};
    if (!by || (!is_declared(left) && !is_declared(right))) { return stdx::option<operand>{}; }
    // What a type parameter does is what its bounds say
    if (through_reference(left).get_kind() == types::type_kind::STAND_IN) {
        return stdx::option<operand>{};
    }

    if (backing_of(t)) {
        if (const auto changed{TRY(assign(inst, t, *by, lhs, rhs, src))}) { return changed; }
    }
    const auto found{backing_of(t) ? TRY(choose(t, *by, lhs, rhs, src)) : stdx::none};
    if (found && target_of(inst)) { TRY(check_assigned(t, *by, *found, src)); }
    if (!found && a_.comp_.checking_bounds()) {
        if (const auto by_bounds{TRY(promised(inst, t, lhs, rhs, src))}) { return by_bounds; }
    }
    if (!found) { return report_missing(inst, t, *by, lhs, rhs, src); }

    // The call is the operator's own, so what is known of calls holds for it
    const auto&          d{a_.mod().data_of(inst)};
    const auto           outer{std::exchange(a_.calling_, inst)};
    const auto           restore{gsl::finally([&] { a_.calling_ = outer; })};
    std::vector<operand> args;
    args.emplace_back(TRY(lend({.value = lhs, .written = d.bin.lhs}, *found->lhs, src)));
    args.emplace_back(TRY(lend({.value = rhs, .written = d.bin.rhs}, *found->rhs, src)));
    a_.note_borrowed_argument(d.bin.lhs);
    a_.note_borrowed_argument(d.bin.rhs);
    return stdx::option<operand>{
        TRY(call(inst, *found->applied, by->method, std::move(args), src))};
}

auto operators::unary(inst_id inst, tag t, const operand& value, const source& src)
    -> result<stdx::option<operand>> {
    const auto by{backing_of(plain_of(t))};
    auto&      type{through_reference(a_.type_of(value))};
    if (!by || !by->is_unary() || !is_declared(type) || a_.awaits_type(value)) {
        return stdx::option<operand>{};
    }

    const auto& ctx{a_.comp_.ctx()};
    const auto  iface{TRY(interface_for(by->iface, stdx::none, src))};
    const auto  applied{backing_of(t) ? TRY(comp::impls{a_.comp_}.impl_for(type, *iface))
                                      : stdx::none};
    if (!applied) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::OPERATOR_TYPE_MISMATCH,
            fmt::format("operator '{}' cannot be applied to type '{}'",
                        operator_spelling(t),
                        ctx.type_display_name(type)),
            diagnostic_note{.text = backing_of(t)
                                        ? fmt::format("add `impl std.ops.{} for {}`",
                                                      by->iface,
                                                      ctx.type_display_name(type))
                                        : fmt::format("only integers wrap; a type defines `{}`",
                                                      operator_spelling(plain_of(t))),
                            .at   = stdx::none});
    }

    const auto           written{a_.mod().data_of(inst).un.operand};
    const auto           outer{std::exchange(a_.calling_, inst)};
    const auto           restore{gsl::finally([&] { a_.calling_ = outer; })};
    std::vector<operand> args;
    args.emplace_back(TRY(lend({.value = value, .written = written}, type, src)));
    a_.note_borrowed_argument(written);
    return stdx::option<operand>{TRY(call(inst, *applied, by->method, std::move(args), src))};
}

auto operators::report_missing(inst_id        inst,
                               tag            t,
                               const backing& by,
                               const operand& lhs,
                               const operand& rhs,
                               const source&  src) -> result<stdx::option<operand>> {
    // Only integers wrap or saturate, whatever the type defines
    const auto note{backing_of(t) ? TRY(missing_note(by, lhs, rhs, src))
                                  : fmt::format("only integers wrap or saturate; a type defines "
                                                "`{}`",
                                                operator_spelling(plain_of(t)))};
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::OPERATOR_TYPE_MISMATCH,
                           messages::operator_mismatch(a_.comp_.ctx(),
                                                       spelled(inst, t),
                                                       through_reference(a_.type_of(lhs)),
                                                       through_reference(a_.type_of(rhs))),
                           diagnostic_note{.text = note, .at = stdx::none});
}

auto operators::missing_note(const backing& by,
                             const operand& lhs,
                             const operand& rhs,
                             const source&  src) -> result<std::string> {
    const auto& ctx{a_.comp_.ctx()};
    auto&       left{through_reference(a_.type_of(lhs))};
    auto&       right{through_reference(a_.type_of(rhs))};

    // The two in the other order may be what the type defines
    if (!awaits_type(rhs)) {
        const auto takes{TRY(method_sets{a_}.best_lent(lhs, TRY(rights_of(right, by, src)), src))};
        if (!takes.empty()) {
            return fmt::format("it is defined for '{}' and '{}' in that order; swap the two",
                               ctx.type_display_name(right),
                               ctx.type_display_name(*takes.front()));
        }
    }
    if (!awaits_type(lhs)) {
        std::vector<std::string> named;
        for (const auto type : TRY(rights_of(left, by, src))) {
            named.emplace_back(fmt::format("'{}'", ctx.type_display_name(*type)));
        }
        if (!named.empty()) {
            return fmt::format("'{}' defines it for {} on the right",
                               ctx.type_display_name(left),
                               fmt::join(named, " and "));
        }
    }
    const auto named{[&](const operand& value, types::type& type) {
        return awaits_type(value) ? std::string{"..."} : ctx.type_display_name(type);
    }};
    return fmt::format(
        "add `impl std.ops.{}({}) for {}`", by.iface, named(rhs, right), named(lhs, left));
}

} // namespace ghoti::sema::analysis
