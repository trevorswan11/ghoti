#include "operators.hh"

#include <algorithm>
#include <utility>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "calls.hh"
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
    switch (t) {
    case tag::add:     return backing{.iface = "Add", .method = "add"};
    case tag::sub:     return backing{.iface = "Sub", .method = "sub"};
    case tag::mul:     return backing{.iface = "Mul", .method = "mul"};
    case tag::div:     return backing{.iface = "Div", .method = "div"};
    case tag::mod:     return backing{.iface = "Rem", .method = "rem"};
    case tag::bit_and: return backing{.iface = "BitAnd", .method = "bit_and"};
    case tag::bit_or:  return backing{.iface = "BitOr", .method = "bit_or"};
    case tag::bit_xor: return backing{.iface = "BitXor", .method = "bit_xor"};
    case tag::shl:     return backing{.iface = "Shl", .method = "shl"};
    case tag::shr:     return backing{.iface = "Shr", .method = "shr"};
    case tag::neg:     return backing{.iface = "Neg", .method = "neg", .unary = true};
    case tag::bit_not: return backing{.iface = "BitNot", .method = "bit_not", .unary = true};
    default:           return stdx::none;
    }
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
    const auto made{TRY(a_.comp_.prelude_decl(by.iface, a_.u_, src))};
    const auto ctor{made.as_opt<generic_ref>()};
    ASSERT(ctor, "a binary operator's interface is a type constructor");
    comp::impls                              impls{a_.comp_};
    std::vector<gsl::not_null<types::type*>> found;
    for (const auto iface : TRY(impls.impl_interfaces(lhs))) {
        const auto n{a_.comp_.nominal_of(*iface)};
        if (!n || !n->creator || n->creator->owner != ctor->fn->owner ||
            n->creator->decl != ctor->fn->decl || !TRY(impls.impl_for(lhs, *iface))) {
            continue;
        }
        const auto& given{n->creator->bindings.front().value};
        if (given && a_.comp_.constants().is_type(*given)) {
            found.emplace_back(&a_.comp_.constants().type_at(*given));
        }
    }
    return found;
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

    const auto found{backing_of(t) ? TRY(choose(t, *by, lhs, rhs, src)) : stdx::none};
    if (!found) { return report_missing(t, *by, lhs, rhs, src); }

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
    if (!by || !by->unary || !is_declared(type) || a_.awaits_type(value)) {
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

auto operators::report_missing(tag            t,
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
                                                       operator_spelling(t),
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
