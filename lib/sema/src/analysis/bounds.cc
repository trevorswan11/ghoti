#include "bounds.hh"

#include <algorithm>
#include <string_view>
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
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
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
        if (const auto iface{TRY(interface_naming(*at, name, src))}) {
            if (!has_method(a_.comp_, *iface, name)) { break; }
            return stdx::option<bounded_receiver>{bounded_receiver{
                .owner = &comp::impls{a_.comp_}.subject_of(*at), .iface = iface.get()}};
        }
    }
    return stdx::option<bounded_receiver>{};
}

auto bounds::member_of(types::type& owner, std::string_view name, const source& src) const
    -> result<operand> {
    const auto iface{TRY(interface_naming(owner, name, src))};
    // A type's own constant stays ahead of the item an interface gives by default
    if (!iface ||
        (!has_method(a_.comp_, *iface, name) && comp::impls{a_.comp_}.declares(owner, name))) {
        return a_.member_of(owner, name, src);
    }

    auto member{TRY(a_.interface_member_of(owner, *iface, name, src))};
    if (const auto method{member.as_opt<function_ref>()}) {
        lsp_index{a_}.note_method(src, *method->fn);
        lsp_index{a_}.note_resolved_member(src, member);
    }
    return member;
}

auto bounds::interface_naming(types::type& owner, std::string_view name, const source& src) const
    -> result<stdx::option<types::type&>> {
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
        for (const auto& required : comp::conformance{comp}.interface_requirements(*n)) {
            auto& next{types::bound_interface(*required.type)};
            if (!std::ranges::contains(pending, gsl::not_null{&next})) {
                pending.emplace_back(&next);
            }
        }
    }

    stdx::option<types::type&> found;
    stdx::option<operand>      member;
    for (const auto iface : naming) {
        // A `dyn` or a type built from a stand-in meets its bound with no impl of its own
        const auto applied{TRY(comp::impls{comp}.impl_for(subject, *iface))};
        if (!applied) { continue; }
        if (naming.size() == 1) { return stdx::option<types::type&>{*iface}; }

        const auto given{TRY(comp::impls{comp}.impl_member(*applied, name, src))};
        if (!given) { continue; }
        if (!found) {
            found.emplace(*iface);
            member.emplace(*given);
            continue;
        }
        if (same_function(*member, *given)) { continue; }
        return comp.report(a_.u_,
                           src,
                           sema::error::AMBIGUOUS_METHOD,
                           fmt::format("`{}` gets a member `{}` from both `{}` and `{}`; name the "
                                       "one meant, as `{}.{}(...)` does",
                                       comp.ctx().type_display_name(owner),
                                       name,
                                       comp.ctx().type_display_name(*found),
                                       comp.ctx().type_display_name(*iface),
                                       comp.ctx().type_display_name(*found),
                                       name));
    }
    return found;
}

} // namespace ghoti::sema::analysis
