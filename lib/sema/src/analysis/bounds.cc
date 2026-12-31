#include "bounds.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "conformance.hh"
#include "dyn.hh"
#include "impls.hh"
#include "index.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto has_method(compilation& comp, const types::type& iface, std::string_view name)
    -> bool {
    const auto n{comp.nominal_of(iface)};
    return n && std::ranges::contains(
                    comp::dyn{comp}.interface_methods(*n), name, &interface_method::name);
}

// What a call through `iface` is written as, which only a method with a `self` can be
[[nodiscard]] auto naming_hint(compilation& comp, const types::type& iface, std::string_view name)
    -> std::string {
    const auto n{comp.nominal_of(iface)};
    if (!n) { return {}; }
    const auto methods{comp::dyn::interface_methods(*n)};
    const auto method{std::ranges::find(methods, name, &interface_method::name)};
    if (method == methods.end() || !shape_of_signature(*n->owner->uir, method->func).has_self) {
        return {};
    }
    return fmt::format(
        "; name the one meant, as `{}.{}(...)` does", comp.ctx().type_display_name(iface), name);
}

// Whether two members are one function, as an own method meeting two interfaces is
[[nodiscard]] auto same_function(const operand& a, const operand& b) -> bool {
    if (const auto first{a.as_opt<function_ref>()}) {
        const auto second{b.as_opt<function_ref>()};
        return second && first->fn == second->fn;
    }
    const auto first{a.as_opt<generic_ref>()};
    const auto second{b.as_opt<generic_ref>()};
    return first && second && first->fn == second->fn;
}

} // namespace

auto bounds::receiver_of(const operand& object, std::string_view name, const source& src) const
    -> result<stdx::option<bounded_receiver>> {
    if (!a_.bounds_) { return stdx::option<bounded_receiver>{}; }

    // The outermost bounded type wins, since a `T` may itself be a pointer
    for (stdx::option<types::type&> at{a_.type_of(object)}; at; at = types::pointee_of(*at)) {
        const auto found{TRY(interfaces_naming(*at, name, src))};
        if (found.empty()) { continue; }
        if (!has_method(a_.comp_, *found.front(), name)) { break; }
        auto& owner{comp::impls{a_.comp_}.subject_of(*at)};
        return stdx::option<bounded_receiver>{bounded_receiver{
            .owner = &owner,
            .iface = found.front(),
            .among = found.size() == 1 ? stdx::option<method_set>{}
                                       : stdx::option<method_set>{
                                             method_sets{a_}.among(owner, name, found, false)}}};
    }
    return stdx::option<bounded_receiver>{};
}

auto bounds::member_of(types::type& owner, std::string_view name, const source& src) const
    -> result<operand> {
    const auto found{TRY(interfaces_naming(owner, name, src))};
    // A type's own constant stays ahead of the item an interface gives by default
    if (found.empty() || (!has_method(a_.comp_, *found.front(), name) &&
                          comp::impls{a_.comp_}.declares(owner, name))) {
        return a_.member_of(owner, name, src);
    }
    if (found.size() > 1) { return operand{method_sets{a_}.among(owner, name, found, false)}; }

    auto member{TRY(a_.interface_member_of(owner, *found.front(), name, src))};
    if (const auto method{member.as_opt<function_ref>()}) {
        lsp_index{a_}.note_method(src, *method->fn);
        lsp_index{a_}.note_resolved_member(src, member);
    }
    return member;
}

auto bounds::explain_shared_name(types::type&               owner,
                                 std::string_view           name,
                                 usize                      before,
                                 const source&              src,
                                 stdx::option<types::type&> through) const -> void {
    // Only an argument that doesn't fit suggests the other method was meant
    const auto call{compilation::span_of(a_.u_, src)};
    const auto about_call{[&](const sema::diagnostic& d) {
        const auto code{d.get_error()};
        const auto at{d.get_span()};
        return (code == sema::error::ARITY_MISMATCH || code == sema::error::TYPE_MISMATCH) &&
               d.origin().get() == a_.u_.source.get() && at && call.start <= at->start &&
               at->start < call.end;
    }};
    auto&      reported{a_.comp_.reported()};
    if (before >= reported.size() ||
        std::none_of(reported.begin() + static_cast<isize>(before), reported.end(), about_call)) {
        return;
    }

    const auto tried{a_.comp_.speculate()};
    const auto other{other_method(owner, name, through, src)};
    a_.comp_.abandon(tried);
    if (!other || !*other) { return; }
    for (auto& d : reported.split_off(before)) {
        if (about_call(d)) { d.with_note((*other)->text, (*other)->at); }
        reported.emplace_back(std::move(d));
    }
}

auto bounds::other_method(types::type&               owner,
                          std::string_view           name,
                          stdx::option<types::type&> through,
                          const source& src) const -> result<stdx::option<diagnostic_note>> {
    using note = stdx::option<diagnostic_note>;
    auto&       comp{a_.comp_};
    const auto& ctx{comp.ctx()};
    comp::impls impls{comp};
    if (!through) {
        const auto bounding{TRY(interfaces_naming(owner, name, src))};
        if (bounding.size() == 1) { through = *bounding.front(); }
    }

    // The type's own, from its body or an inherent impl
    const auto applied{TRY(impls.impls_seen_from(a_.u_, owner, name))};
    stdx::option<std::pair<const unit&, decl_id>> own;
    if (const auto n{comp.nominal_of(owner)}) {
        if (const auto decl{comp::conformance::declared_in(*n, name)}) {
            own.emplace(*n->owner, *decl);
        }
    }
    for (const auto impl : applied) {
        if (own || impl->interface) { continue; }
        if (const auto decl{comp::impls::written_in(*impl->entry, name)}) {
            own.emplace(*impl->entry->owner, *decl);
        }
    }
    if (!own) { return note{}; }

    if (through) {
        const auto impl{TRY(impls.impl_for(owner, *through))};
        // One function that meets the interface is no other
        if (!impl || comp::conformance{comp}.met_by_body(*impl, name)) { return note{}; }
        const auto& [u, decl]{*own};
        return note{compilation::located_note(
            u,
            source{*u.uir->decl_at(decl).node},
            fmt::format("this calls the `{}` of `{}`, and `{}` has its own here",
                        name,
                        ctx.type_display_name(*through),
                        ctx.type_display_name(owner)))};
    }

    for (const auto impl : applied) {
        if (!impl->interface || !has_method(comp, *impl->interface, name) ||
            comp::conformance{comp}.met_by_body(*impl, name)) {
            continue;
        }
        const auto& u{*impl->entry->owner};
        const auto  decl{comp::impls::written_in(*impl->entry, name)};
        return note{compilation::located_note(
            u,
            decl ? source{*u.uir->decl_at(*decl).node} : u.uir->src_of(impl->entry->inst),
            fmt::format("`{}` gives `{}` another `{}`, which `{}.{}(...)` calls",
                        ctx.type_display_name(*impl->interface),
                        ctx.type_display_name(owner),
                        name,
                        ctx.type_display_name(*impl->interface),
                        name))};
    }
    return note{};
}

auto bounds::interfaces_naming(types::type& owner, std::string_view name, const source& src) const
    -> result<std::vector<gsl::not_null<types::type*>>> {
    auto&                                    comp{a_.comp_};
    auto&                                    subject{comp::impls{comp}.subject_of(owner)};
    std::vector<gsl::not_null<types::type*>> pending;
    for (auto scope{a_.bounds_}; scope; scope = scope->outer) {
        for (const auto& held : scope->bounds) {
            if (&comp::impls{comp}.subject_of(*held.subject) == &subject) {
                pending.emplace_back(&types::bound_interface(*held.iface));
            }
        }
    }

    // An interface's own `name` hides the one its requirements have
    std::vector<gsl::not_null<types::type*>> naming;
    for (usize i{0}; i < pending.size(); ++i) {
        const auto iface{pending[i]};
        const auto n{comp.nominal_of(*iface)};
        if (!n || std::ranges::contains(naming, iface)) { continue; }
        if (comp::impls{comp}.interface_names(*n, name)) {
            naming.emplace_back(iface);
            continue;
        }
        for (const auto& required : comp::conformance{comp}.requirements_for(*n, subject)) {
            auto& next{types::bound_interface(*required.type)};
            if (!std::ranges::contains(pending, gsl::not_null{&next})) {
                pending.emplace_back(&next);
            }
        }
    }

    // Every type with these bounds has what an impl for all of them gives
    if (naming.empty()) {
        naming = TRY(comp::impls{comp}.given_by_bounds(a_.u_, subject, pending, name));
    }

    std::vector<gsl::not_null<types::type*>> found;
    std::vector<operand>                     members;
    for (const auto iface : naming) {
        // A `dyn` or a type built from a stand-in meets its bound with no impl of its own
        const auto applied{TRY(comp::impls{comp}.impl_for(subject, *iface))};
        if (!applied) { continue; }
        if (naming.size() == 1) { return naming; }

        const auto given{TRY(comp::impls{comp}.impl_member(*applied, name, src))};
        if (!given || std::ranges::any_of(members, [&](const operand& member) {
                return same_function(member, *given);
            })) {
            continue;
        }
        found.emplace_back(iface);
        members.emplace_back(*given);
        if (method_sets{a_}.related(found, name) || found.size() == 1) { continue; }
        return comp.report(a_.u_,
                           src,
                           sema::error::AMBIGUOUS_METHOD,
                           fmt::format("`{}` gets a member `{}` from both `{}` and `{}`{}",
                                       comp.ctx().type_display_name(owner),
                                       name,
                                       comp.ctx().type_display_name(*found.front()),
                                       comp.ctx().type_display_name(*iface),
                                       naming_hint(comp, *found.front(), name)));
    }
    return found;
}

} // namespace ghoti::sema::analysis
