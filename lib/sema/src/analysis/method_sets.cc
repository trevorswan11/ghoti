#include "method_sets.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "calls.hh"
#include "dyn.hh"
#include "impls.hh"
#include "index.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

auto method_sets::of(types::type& owner, std::string_view name) const
    -> result<stdx::option<method_set>> {
    // The type's own comes first, whatever its impls give
    comp::impls impls{a_.comp_};
    if (TRY(impls.has_own(a_.u_, owner, name))) { return stdx::option<method_set>{}; }

    iface_list interfaces;
    for (const auto applied : TRY(impls.impls_seen_from(a_.u_, owner, name))) {
        if (applied->interface) { interfaces.emplace_back(applied->interface.raw()); }
    }
    if (!related(interfaces, name)) { return stdx::option<method_set>{}; }
    const bool open{TRY(impls.has_interface_bound_method(
        owner,
        name,
        interfaces.empty() ? stdx::option<types::type&>{}
                           : stdx::option<types::type&>{*interfaces.front()}))};
    if (!open && interfaces.size() < 2) { return stdx::option<method_set>{}; }
    return stdx::option<method_set>{among(owner, name, interfaces, open)};
}

auto method_sets::among(types::type&      owner,
                        std::string_view  name,
                        const iface_list& interfaces,
                        bool              open) const -> method_set {
    const auto kept{
        make_uninit_span<gsl::not_null<types::type*>>(a_.comp_.ctx().arena, interfaces.size())};
    std::ranges::copy(interfaces, kept.begin());
    return method_set{
        .owner = &owner, .name = a_.comp_.lasting_name(name), .interfaces = kept, .open = open};
}

auto method_sets::related(const iface_list& interfaces, std::string_view name) const -> bool {
    stdx::option<const instance&> ctor;
    for (const auto iface : interfaces) {
        const auto n{a_.comp_.nominal_of(*iface)};
        if (!n || !std::ranges::contains(
                      comp::dyn::interface_methods(*n), name, &interface_method::name)) {
            return false;
        }
        if (interfaces.size() == 1) { return true; }
        if (!n->creator) { return false; }
        if (!ctor) { ctor = *n->creator; }
        if (ctor->owner != n->creator->owner || ctor->decl != n->creator->decl) { return false; }
    }
    return true;
}

auto method_sets::pick(const method_set&        set,
                       gsl::span<const operand> args,
                       bool                     on_value,
                       const source&            src) const -> result<stdx::option<types::type&>> {
    const auto  found{TRY(by_arguments(set, args, on_value, src))};
    const auto& ctx{a_.comp_.ctx()};
    if (found.needs_result) { return stdx::option<types::type&>{}; }
    if (found.interfaces.size() == 1) {
        return stdx::option<types::type&>{*found.interfaces.front()};
    }

    if (found.interfaces.empty()) {
        std::vector<std::string> given;
        for (const auto& arg : args) {
            given.emplace_back(a_.awaits_type(arg)
                                   ? std::string{"an untyped literal"}
                                   : fmt::format("'{}'", ctx.type_display_name(a_.type_of(arg))));
        }
        const iface_list all(set.interfaces.begin(), set.interfaces.end());
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`{}` has no `{}` that takes {}{}",
                        ctx.type_display_name(*set.owner),
                        set.name,
                        fmt::join(given, " and "),
                        all.empty() ? std::string{}
                                    : fmt::format("; it has the one of {}", named(all))));
    }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::AMBIGUOUS_METHOD,
                           fmt::format("`{}` gets a `{}` that takes this from {}; give the "
                                       "argument the type of one, as `@as(T, x)` does",
                                       ctx.type_display_name(*set.owner),
                                       set.name,
                                       named(found.interfaces)));
}

auto method_sets::pick(const method_set&    set,
                       gsl::span<const ref> args,
                       gsl::span<const u32> pack_mask,
                       bool                 on_value,
                       const source&        src) const -> result<stdx::option<types::type&>> {
    const auto values{TRY(operands_of(args, pack_mask, src))};
    return pick(set, gsl::span<const operand>{values}, on_value, src);
}

auto method_sets::returning(const method_set&    set,
                            gsl::span<const ref> args,
                            gsl::span<const u32> pack_mask,
                            bool                 on_value,
                            const types::type&   wanted,
                            const source&        src) const -> result<iface_list> {
    const auto values{TRY(operands_of(args, pack_mask, src))};
    auto       found{TRY(by_arguments(set, values, on_value, src)).interfaces};
    iface_list kept;
    for (const auto iface : found) {
        const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
        const auto fn{member.as_opt<function_ref>()};
        if (fn && types::is_same_unqualified(
                      fn->fn->type->get_data().as<types::function>().return_type, wanted)) {
            kept.emplace_back(iface);
        }
    }
    return kept;
}

auto method_sets::pick_as(const method_set&      set,
                          const types::function& signature,
                          const source&          src) const -> result<operand> {
    // An impl's open parameters are solved from the signature's own, as from arguments
    std::vector<operand> params;
    for (const auto param : signature.params) {
        params.emplace_back(gir::value{gir::local_id{}, *param});
    }
    const auto same{[](const types::type& want, const types::type& have) {
        return want.get_kind() == types::type_kind::AUTO || types::is_same_unqualified(want, have);
    }};
    iface_list fitting;
    for (const auto iface : TRY(by_arguments(set, params, false, src)).interfaces) {
        const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
        const auto fn{member.as_opt<function_ref>()};
        if (!fn) { continue; }
        const auto& have{fn->fn->type->get_data().as<types::function>()};
        if (same(signature.return_type, have.return_type) &&
            std::ranges::equal(signature.params, have.params, [&](const auto& w, const auto& h) {
                return same(*w, *h);
            })) {
            fitting.emplace_back(iface);
        }
    }
    if (fitting.size() == 1) { return method(set, *fitting.front(), src); }
    return report_unpicked(set, src);
}

auto method_sets::method(const method_set& set, types::type& iface, const source& src) const
    -> result<operand> {
    auto member{TRY(a_.interface_member_of(*set.owner, iface, set.name, src))};
    if (const auto fn{member.as_opt<function_ref>()}) {
        lsp_index{a_}.note_method(src, *fn->fn);
        lsp_index{a_}.note_resolved_member(src, member);
    }
    return member;
}

auto method_sets::report_unpicked(const method_set& set, const source& src) const
    -> stdx::err<stop> {
    const iface_list all(set.interfaces.begin(), set.interfaces.end());
    const auto       shown{a_.comp_.ctx().type_display_name(*set.owner)};
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::AMBIGUOUS_METHOD,
        all.size() < 2 ? fmt::format("which `{}` this is depends on the type it takes, so `{}.{}` "
                                     "is called, or given to what has a function type that fits",
                                     set.name,
                                     shown,
                                     set.name)
                       : fmt::format("`{}` gets a `{}` from {}; call it, or give it to what has "
                                     "the function type of one",
                                     shown,
                                     set.name,
                                     named(all)));
}

auto method_sets::by_arguments(const method_set&        set,
                               gsl::span<const operand> args,
                               bool                     on_value,
                               const source&            src) const -> result<picked> {
    iface_list interfaces(set.interfaces.begin(), set.interfaces.end());
    bool       needs_result{false};
    if (set.open) {
        std::vector<stdx::option<types::type&>> given;
        for (const auto& arg : args) {
            given.emplace_back(a_.awaits_type(arg) ? stdx::option<types::type&>{}
                                                   : stdx::option<types::type&>{a_.type_of(arg)});
        }
        const auto solved{TRY(
            comp::impls{a_.comp_}.interfaces_by_arguments(*set.owner, set.name, given, on_value))};
        needs_result = solved.needs_result;
        for (const auto iface : solved.interfaces) {
            if (!std::ranges::contains(interfaces, iface)) { interfaces.emplace_back(iface); }
        }
    }

    // The ones every argument fits best are left
    picked out;
    auto   best{fit::NONE};
    for (const auto iface : interfaces) {
        const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
        auto       level{fit::EXACT};
        if (const auto fn{member.as_opt<function_ref>()}) {
            const auto& params{fn->fn->params};
            const usize skipped{on_value && fn->fn->self_modifier ? 1UZ : 0UZ};
            if (args.size() + skipped > params.size()) { level = fit::NONE; }
            for (usize i{0}; i < args.size() && level != fit::NONE; ++i) {
                level = std::min(level, TRY(fit_of(args[i], *params[i + skipped], src)));
            }
        } else if (!args.empty()) {
            // A generic method's parameters are known only once it is called
            level = fit::CONVERTS;
        }
        if (level == fit::NONE || level < best) { continue; }
        if (level > best) { out.interfaces.clear(); }
        best = level;
        out.interfaces.emplace_back(iface);
    }

    // What the arguments don't tell apart, a result may
    const auto results_differ{[&] -> result<bool> {
        stdx::option<const types::type&> first;
        for (const auto iface : out.interfaces) {
            const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
            const auto fn{member.as_opt<function_ref>()};
            if (!fn) { return false; }
            const auto& returned{fn->fn->type->get_data().as<types::function>().return_type};
            if (first && !types::is_same_unqualified(*first, returned)) { return true; }
            first = returned;
        }
        return false;
    }};
    out.needs_result = needs_result || (out.interfaces.size() > 1 && TRY(results_differ()));
    return out;
}

auto method_sets::fit_of(const operand& arg, types::type& param, const source& src) const
    -> result<fit> {
    auto& given{a_.type_of(arg)};
    if (param.is_poison() || given.is_poison()) { return stdx::err{stop::POISON}; }
    if (a_.awaits_type(arg) || arg.is<merge_ref>()) {
        return TRY(literal_fits(arg, param, src)) ? fit::CONVERTS : fit::NONE;
    }

    // A view's own mutability is part of what it is, and a value's isn't
    const bool is_view{types::pointee_of(given) || given.get_kind() == types::type_kind::SLICE};
    if (is_view ? &given == &param : types::is_same_unqualified(given, param)) {
        return fit::EXACT;
    }
    if (!a_.converts(arg, param, src)) { return fit::NONE; }
    return types::is_same_unqualified(given, param) ? fit::SAME : fit::CONVERTS;
}

auto method_sets::literal_fits(const operand& arg, types::type& target, const source& src) const
    -> result<bool> {
    if (!a_.untyped_takes(arg, target)) { return false; }
    const auto init{arg.as_opt<anon_init>()};
    if (!init || a_.mod().tag_of(init->inst) != tag::init_struct) { return true; }

    TRY(a_.comp_.require_fields(a_.u_, src, target));
    const auto st{target.get_data().as_opt<types::struct_t>()};
    const auto ut{target.get_data().as_opt<types::union_t>()};
    if (!st && !ut) { return true; }
    auto rec{a_.record(init->inst)};
    rec.skip_ref();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto name{rec.str_field()};
        rec.skip_ref();
        const bool has{st ? std::ranges::contains(st->field_names, name)
                          : std::ranges::contains(ut->field_names, name)};
        if (!has) { return false; }
    }
    return true;
}

auto method_sets::operands_of(gsl::span<const ref> args,
                              gsl::span<const u32> pack_mask,
                              const source&        src) const -> result<std::vector<operand>> {
    std::vector<operand> values;
    if (std::ranges::any_of(pack_mask, [](u32 word) { return word != 0; })) {
        for (auto& arg : TRY(calls{a_}.expanded_args(args, pack_mask, src))) {
            values.emplace_back(std::move(arg.value));
        }
        return values;
    }
    for (const auto arg : args) { values.emplace_back(TRY(a_.resolve(arg, src))); }
    return values;
}

auto method_sets::named(const iface_list& list) const -> std::string {
    std::vector<std::string> names;
    for (const auto iface : list) {
        names.emplace_back(fmt::format("`{}`", a_.comp_.ctx().type_display_name(*iface)));
    }
    if (names.size() == 1) { return names.front(); }
    const auto last{std::move(names.back())};
    names.pop_back();
    return fmt::format("{} and {}", fmt::join(names, ", "), last);
}

} // namespace ghoti::sema::analysis
