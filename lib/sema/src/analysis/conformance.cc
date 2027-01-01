#include "conformance.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/id.hh"
#include "attributes.hh"
#include "bounded_bodies.hh"
#include "conversions.hh"
#include "decls.hh"
#include "dyn.hh"
#include "generics.hh"
#include "impls.hh"
#include "markers.hh"
#include "members.hh"
#include "module/sema/error.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace { using modifier = ast::type_modifier::modifier; } // namespace

auto shape_of_signature(const module_t& m, inst_id func) -> self_shape {
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    self_shape    shape{.count = params.size()};
    if (params.empty()) { return shape; }

    record_reader p{m, m.data_of(params.front()).pl.extra};
    p.skip_str().skip_body().skip_body();
    const auto param_flags{p.u32_field()};
    const auto how{static_cast<modifier>(p.u32_field())};
    if ((param_flags & flags::PARAM_SELF) != 0) {
        shape.has_self = true;
        shape.how      = how;
    }
    return shape;
}

auto associated_items(const module_t& m, inst_id iface, bool types)
    -> std::vector<associated_item> {
    record_reader rec{m, m.data_of(iface).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();

    std::vector<associated_item> items;
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto name{rec.str_field()};
            rec.skip_body();
            const bool defaulted{!rec.body_field().empty()};
            if ((list == 0) == types) { items.emplace_back(associated_item{name, defaulted}); }
        }
    }
    return items;
}

namespace {

// Whether all that went wrong is that a type lacks what a bound asks
[[nodiscard]] auto only_unmet(gsl::span<const sema::error> errors) -> bool {
    return std::ranges::all_of(errors, [](auto e) { return e == sema::error::UNMET_BOUND; });
}

[[nodiscard]] auto where_items(record_reader& rec) -> std::vector<where_check> {
    std::vector<where_check> items;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto subject{rec.body_field()};
        items.emplace_back<where_check>({.subject = subject, .bound = rec.body_field()});
    }
    return items;
}

} // namespace

auto func_where(const module_t& m, inst_id func) -> std::vector<where_check> {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32().skip_u32().skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_u32().skip_refs(); }
    return where_items(rec);
}

auto func_return_bound(const module_t& m, inst_id func) -> std::vector<gsl::span<const inst_id>> {
    record_reader rec{m, m.data_of(func).pl.extra};
    rec.skip_body().skip_body().skip_body().skip_u32().skip_u32().skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_u32().skip_refs(); }
    DISCARD(where_items(rec));
    std::vector<gsl::span<const inst_id>> bounds;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { bounds.emplace_back(rec.body_field()); }
    return bounds;
}

auto impl_where(const module_t& m, inst_id impl) -> std::vector<where_check> {
    record_reader rec{m, m.data_of(impl).pl.extra};
    rec.skip_body().skip_body().skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { DISCARD(rec.decl_field()); }
    return where_items(rec);
}

auto impl_flags(const module_t& m, inst_id impl) -> u32 {
    record_reader rec{m, m.data_of(impl).pl.extra};
    rec.skip_body().skip_body().skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { DISCARD(rec.decl_field()); }
    DISCARD(where_items(rec));
    return rec.u32_field();
}

auto aggregate_derives(const module_t& m, inst_id aggregate) -> std::vector<inst_id> {
    const auto    t{m.tag_of(aggregate)};
    record_reader rec{m, m.data_of(aggregate).pl.extra};
    rec.skip_u32();
    if (t == tag::union_decl) { rec.skip_u32().skip_body(); }
    rec.skip_body();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }

    // Fields or values, then member declarations
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        rec.skip_str();
        if (t == tag::struct_decl) { rec.skip_u32().skip_body(); }
        if (t != tag::enum_decl) { rec.skip_body(); }
        rec.skip_body();
    }
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { DISCARD(rec.decl_field()); }

    std::vector<inst_id> derives;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        derives.emplace_back(*as_inst(m.data_of(rec.body_field().back()).un.operand));
    }
    return derives;
}

auto is_derived(const impl_entry& entry) -> bool {
    if (entry.derived_as) { return true; }
    return (impl_flags(*entry.owner->uir, entry.inst) & flags::IMPL_DERIVED) != 0;
}

namespace {

// Whether what a type is read from spells `@This()`
[[nodiscard]] auto names_this(const module_t& m, gsl::span<const inst_id> body) -> bool {
    return std::ranges::any_of(body, [&](inst_id i) {
        if (m.tag_of(i) == tag::builtin) {
            record_reader call{m, m.data_of(i).pl.extra};
            if (static_cast<syntax::builtin_t>(call.u32_field()) == syntax::builtin_t::THIS) {
                return true;
            }
        }
        // It may be in an arm of an `if`
        bool nested{false};
        uir::each_operand(
            m, i, [](ref) {}, [&](auto arm) { nested = nested || names_this(m, arm); });
        return nested;
    });
}

// The type bodies of `interface : A + B`, which follow the interface's methods
[[nodiscard]] auto requirement_bodies(const module_t& m, inst_id iface)
    -> std::vector<gsl::span<const inst_id>> {
    record_reader rec{m, m.data_of(iface).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            rec.skip_str().skip_body().skip_body();
        }
    }
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        rec.skip_str().skip_u32().skip_body().skip_body();
    }

    std::vector<gsl::span<const inst_id>> bodies;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { bodies.emplace_back(rec.body_field()); }
    return bodies;
}

// Impls may weaken mutability (not strengthen), must match ptr/ref, and preserve `mut?`
[[nodiscard]] auto self_compatible(modifier required, modifier provided) -> bool {
    const auto is_poly{
        [](modifier h) { return h == modifier::POLY_REF || h == modifier::POLY_PTR; }};
    if (is_poly(required) || is_poly(provided)) { return required == provided; }
    switch (required) {
    case modifier::PTR:     return provided == modifier::PTR;
    case modifier::MUT_PTR: return provided == modifier::MUT_PTR || provided == modifier::PTR;
    case modifier::REF:     return provided == modifier::REF;
    case modifier::MUT_REF: return provided == modifier::MUT_REF || provided == modifier::REF;
    default:                return provided == modifier::VALUE;
    }
}

} // namespace

auto comp::conformance::check_impls(types::type&                                   target,
                                    stdx::option<types::type&>                     iface,
                                    gsl::span<const gsl::not_null<impl_instance*>> applied)
    -> void {
    // A check may apply the impls again, which it then has nothing left to do for
    const impl_group_key checked{.target = &target, .interface = iface};
    if (!c_.checked_impls_.insert(checked).second) { return; }
    const auto& ctx{c_.ctx_};

    // A parent that checked this type reported what its own impls get wrong
    const bool again{c_.inherited_checks_.contains(checked)};
    const auto reported{[&](const impl_instance& impl) { return again && impl.sealed; }};
    if (std::ranges::all_of(applied, [&](const auto impl) { return reported(*impl); })) { return; }

    // An impl belongs to the module that declares its interface or its target
    const auto home{[&](types::type& t) -> const unit* {
        const auto n{c_.nominal_of(t)};
        return n ? n->owner.get() : nullptr;
    }};
    for (const auto impl : applied) {
        if (reported(*impl)) { continue; }
        const auto& u{*impl->entry->owner};
        const bool  target_here{home(*impl->target) == &u};
        const auto& at{u.uir->src_of(impl->entry->inst)};
        // An anonymous struct has no name of its own for an impl to be written against
        if (types::anonymous_struct_of(*impl->target) && impl->params.empty()) {
            DISCARD(c_.report(u,
                              at,
                              sema::error::ORPHAN_IMPL,
                              "An anonymous struct can't be an impl's target; declare a named "
                              "struct with these fields"));
            continue;
        }
        // Every module shares a tuple's type, so only its interface's module may implement it
        const bool tuple{types::is_tuple(*impl->target)};
        // Also the module of a type the interface is made from, which a blanket impl makes from `T`
        const bool made_here{impl->interface &&
                             (comp::impls{c_}.is_blanket(*impl->entry)
                                  ? comp::impls{c_}.makes_own_argument(*impl->entry)
                                  : comp::conversions{c_}.names_type_of(*impl->interface, u))};
        if (impl->interface && !target_here && !made_here && home(*impl->interface) != &u) {
            DISCARD(c_.report(
                u,
                at,
                sema::error::ORPHAN_IMPL,
                tuple ? "An impl for a tuple is only allowed in the module that declares its "
                        "interface; wrap the tuple in a named struct to implement it here"
                      : "`impl I for T` is only allowed in the module that declares `I`, `T` or a "
                        "type `I` is made from"));
        } else if (!impl->interface && !target_here) {
            DISCARD(c_.report(
                u,
                at,
                sema::error::ORPHAN_IMPL,
                tuple ? "A tuple can't have an inherent impl; declare a named struct that wraps it"
                      : "an inherent `impl T` requires `T` to be declared in this module"));
        }
    }

    // An interface is implemented once per type
    for (usize i{0}; i < applied.size(); ++i) {
        const auto& later{*applied[i]};
        if (!later.interface || reported(later)) { continue; }
        for (usize j{0}; j < i; ++j) {
            if (!applied[j]->interface || &*applied[j]->interface != &*later.interface ||
                c_.overlapping_.contains({applied[j]->entry.get(), later.entry.get()})) {
                continue;
            }
            // The two were taken never to meet, so a type meeting both broke what showed that
            if (const auto proof{c_.disjoint_proof_of(*applied[j]->entry, *later.entry)}) {
                report_met_disjoint(target, *applied[j], later, *proof);
                break;
            }
            const auto& u{*later.entry->owner};
            const auto& first{*applied[j]->entry->owner};
            const bool  opposed{later.entry->negative != applied[j]->entry->negative};
            DISCARD(c_.report(
                u,
                u.uir->src_of(later.entry->inst),
                opposed ? sema::error::IMPL_CONTRADICTS_NEGATIVE : sema::error::DUPLICATE_IMPL,
                fmt::format("`{}` {} `{}`",
                            ctx.type_display_name(target),
                            opposed ? "both implements and is said never to implement"
                            : later.entry->negative ? "is already said never to implement"
                                                    : "already implements",
                            ctx.type_display_name(*later.interface)),
                c_.located_note(
                    first, first.uir->src_of(applied[j]->entry->inst), "the first impl is here")));
            break;
        }
    }

    // An inherent impl adds members of its own, which no other member may share
    struct member_name {
        std::string_view           name;
        gsl::not_null<const unit*> owner;
        decl_id                    decl;
    };
    std::vector<member_name> names;
    if (const auto n{c_.nominal_of(target)}) {
        if (const auto ns{n->owner->uir->namespace_of(n->inst)}) {
            for (const auto decl : ns->decls) {
                names.emplace_back<member_name>(
                    {n->owner->uir->string(n->owner->uir->decl_at(decl).name), n->owner, decl});
            }
        }
    }
    const auto body_count{names.size()};

    // A field already resolved names each value's part, which a method of that name would hide
    const auto fields{[&] -> std::vector<std::string_view> {
        const auto n{c_.nominal_of(target)};
        if (!n || n->state != nominal_state::RESOLVED) { return {}; }
        if (const auto st{target.get_data().as_opt<types::struct_t>()}) {
            return {st->field_names.begin(), st->field_names.end()};
        }
        if (const auto un{target.get_data().as_opt<types::union_t>()}) {
            return {un->field_names.begin(), un->field_names.end()};
        }
        return {};
    }()};
    for (const auto impl : applied) {
        const auto& u{*impl->entry->owner};
        const auto& m{*u.uir};
        const auto  ns{comp::impls::block_of(*impl->entry)};
        if (!ns) { continue; }
        // An impl already reported still gives its names, which a new impl's may share
        const auto before{c_.diagnostics_.size()};
        const auto quiet{gsl::finally([&] {
            if (reported(*impl)) { DISCARD(c_.diagnostics_.split_off(before)); }
        })};
        for (const auto decl : ns->decls) {
            const auto name{m.string(m.decl_at(decl).name)};

            // A trait impl's member the type declares itself would only be reached through `dyn`
            if (impl->interface) {
                const auto own{gsl::span{names}.first(body_count)};
                const auto earlier{std::ranges::find(own, name, &member_name::name)};
                if (earlier == own.end()) { continue; }
                // Two methods may share the name, which their signatures are compared to tell
                if (declared_func(m, m.decl_at(decl)) && body_method_for(*impl, name)) { continue; }
                report_written_twice(*impl, decl, *earlier->owner, earlier->decl);
                continue;
            }
            if (std::ranges::contains(fields, name)) {
                DISCARD(c_.report(u,
                                  source{*m.decl_at(decl).node},
                                  sema::error::DUPLICATE_MEMBER,
                                  fmt::format("`{}` is already a field of `{}`, which a method of "
                                              "that name would hide",
                                              name,
                                              ctx.type_display_name(target))));
                continue;
            }
            if (const auto earlier{std::ranges::find(names, name, &member_name::name)};
                earlier != names.end()) {
                const auto& owner{*earlier->owner};
                DISCARD(c_.report(u,
                                  source{*m.decl_at(decl).node},
                                  sema::error::DUPLICATE_MEMBER,
                                  fmt::format("`{}` is already a member of `{}`",
                                              name,
                                              ctx.type_display_name(target)),
                                  c_.located_note(owner,
                                                  source{*owner.uir->decl_at(earlier->decl).node},
                                                  "the other member is here")));
                continue;
            }
            names.emplace_back<member_name>({name, &u, decl});
        }
    }

    for (const auto impl : applied) {
        if (reported(*impl)) { continue; }
        // A negative impl has nothing to conform with, only a claim to check
        if (impl->entry->negative) {
            check_negative(*impl);
        } else {
            check_conformance(*impl);
        }
    }
}

auto comp::conformance::report_written_twice(const impl_instance& applied,
                                             decl_id              written,
                                             const unit&          owner,
                                             decl_id              own) -> void {
    const auto& u{*applied.entry->owner};
    const auto& d{u.uir->decl_at(written)};
    DISCARD(c_.report(u,
                      source{*d.node},
                      sema::error::DUPLICATE_MEMBER,
                      fmt::format("`{}` is already a member of `{}`, which meets `{}` itself; "
                                  "remove one of them",
                                  u.uir->string(d.name),
                                  c_.ctx_.type_display_name(*applied.target),
                                  c_.ctx_.type_display_name(*applied.interface)),
                      c_.located_note(owner,
                                      source{*owner.uir->decl_at(own).node},
                                      "the type's own member is here")));
}

auto comp::conformance::report_met_disjoint(types::type&          target,
                                            const impl_instance&  first,
                                            const impl_instance&  second,
                                            const disjoint_proof& proof) -> void {
    const auto& ctx{c_.ctx_};
    const auto  at{[&](const impl_entry& entry, std::string text) {
        return c_.located_note(*entry.owner, entry.owner->uir->src_of(entry.inst), std::move(text));
    }};
    const auto  target_name{ctx.type_display_name(target)};
    const auto  iface_name{ctx.type_display_name(*first.interface)};
    const auto  denied_name{ctx.type_display_name(*proof.interface)};

    // The impl that makes this type what a negative impl said none like it would be
    const auto made{proof.by ? comp::impls{c_}.impl_for(target, *proof.interface)
                             : result<stdx::option<impl_instance&>>{stdx::none}};
    const auto exception{made ? *made : stdx::option<impl_instance&>{}};
    const auto before{c_.diagnostics_.size()};
    if (exception && proof.by) {
        const auto& entry{*exception->entry};
        DISCARD(c_.report(*entry.owner,
                          entry.owner->uir->src_of(entry.inst),
                          sema::error::IMPL_CONTRADICTS_NEGATIVE,
                          fmt::format("this impl makes `{}` implement `{}`, which two impls of "
                                      "`{}` rely on a type like it never doing",
                                      target_name,
                                      denied_name,
                                      iface_name),
                          at(*proof.by, "this impl says such a type never does")));
    } else {
        const auto& entry{*second.entry};
        DISCARD(c_.report(*entry.owner,
                          entry.owner->uir->src_of(entry.inst),
                          sema::error::IMPL_CONTRADICTS_NEGATIVE,
                          fmt::format("`{}` meets this impl of `{}` and another, which were taken "
                                      "never to apply to one type",
                                      target_name,
                                      iface_name)));
    }
    // Both impls of the pair are named too, which one note can't do
    const auto first_note{at(*first.entry, fmt::format("one impl of `{}` is here", iface_name))};
    const auto second_note{at(*second.entry, "and the other is here")};
    for (auto& reported : c_.diagnostics_.split_off(before)) {
        reported.with_note(first_note.text, first_note.at);
        reported.with_note(second_note.text, second_note.at);
        c_.diagnostics_.emplace_back(std::move(reported));
    }
}

auto comp::conformance::check_negative(impl_instance& applied) -> void {
    if (!applied.interface) { return; }
    const auto& u{*applied.entry->owner};
    const auto& site{u.uir->src_of(applied.entry->inst)};
    const auto  dynamic{applied.target->get_data().as_opt<types::dyn_t>()};
    if (dynamic && &dynamic->interface == &*applied.interface) {
        DISCARD(c_.report(u,
                          site,
                          sema::error::IMPL_CONTRADICTS_NEGATIVE,
                          fmt::format("`{}` is the interface itself, which it always implements",
                                      c_.ctx_.type_display_name(*applied.target))));
    }
}

auto comp::conformance::check_interface(nominal& iface) -> void {
    const auto& m{*iface.owner->uir};

    // An interface reaching itself through its requirements could never be implemented
    std::vector<gsl::not_null<nominal*>> pending;
    std::vector<gsl::not_null<nominal*>> seen;
    const auto                           follow{[&](nominal& from) {
        for (const auto& required : interface_requirements(from)) {
            // One that only an implementing type can tell stands for itself here
            if (required.type.get() == from.type.get() && !required.per_type.empty()) { continue; }
            if (const auto n{c_.nominal_of(types::bound_interface(*required.type))}) {
                pending.emplace_back(n.get());
            }
        }
    }};
    follow(iface);
    while (!pending.empty()) {
        auto& next{*pending.back()};
        pending.pop_back();
        if (&next == &iface) {
            DISCARD(c_.report(*iface.owner,
                              m.src_of(iface.inst),
                              sema::error::CYCLIC_DEPENDENCY,
                              fmt::format("`{}` requires itself through its requirements",
                                          c_.ctx_.type_display_name(*iface.type))));
            break;
        }
        if (std::ranges::contains(seen, gsl::not_null{&next})) { continue; }
        seen.emplace_back(&next);
        follow(next);
    }

    for (const auto& method : comp::dyn{c_}.interface_methods(iface)) {
        analyzer sig{c_, *iface.owner};
        sig.enter(iface);
        record_reader shape{m, m.data_of(method.func).pl.extra};
        shape.skip_body().skip_body().skip_body().skip_u32();
        if ((shape.u32_field() & flags::BODYLESS) != 0) {
            attributes{sig}.check_bodyless_attributes(method.attrs);
        }

        // A method reading associated items is typed only for an impl that binds them
        if (method.closure) { continue; }
        record_reader rec{m, m.data_of(method.func).pl.extra};
        const auto    params{params_of(m, rec.body_field())};
        const auto    ret{rec.body_field()};
        const auto    written{
            [&](gsl::span<const inst_id> body, const source& at) -> stdx::option<types::type&> {
                // `@This()` is the implementing type, which the interface's own scope can't spell
                if (body.empty() || names_this(m, body)) { return stdx::none; }
                const auto type{sig.signature_type(body, at)};
                return type ? stdx::option<types::type&>{**type} : stdx::none;
            }};
        // A generic method's types depend on what each call binds
        const auto generic{std::ranges::any_of(params, [&](inst_id param) {
            record_reader p{m, m.data_of(param).pl.extra};
            p.skip_str().skip_body().skip_body();
            return (p.u32_field() & (flags::PARAM_COMPTIME | flags::PARAM_PACK)) != 0;
        })};
        if (generic) { continue; }

        for (const auto param : params) {
            record_reader p{m, m.data_of(param).pl.extra};
            p.skip_str();
            const auto type{written(p.body_field(), m.src_of(param))};
            if (type) { DISCARD(type_checks{sig}.check_param(*type, m.src_of(param))); }

            // A later type may ask a parameter's type but never its value, and `self`'s type is
            // the implementer's, which nothing here can name
            auto& bound{type ? *type : c_.ctx_.get_builtin_resolved_type(types::type_kind::VOID_)};
            sig.bind(param, operand{gir::value{gir::local_id{}, bound}});
        }
        const auto& at{m.src_of(method.func)};
        if (const auto type{written(ret, at)}) {
            DISCARD(type_checks{sig}.check_return(*type, at));
        }
    }
}

auto comp::conformance::check_required(nominal& iface, types::type& type, const source& at)
    -> bool {
    // `!J` requires that an implementer never implement `J`
    if (types::is_bound_kind(type.get_kind()) || types::negated_interface(type)) { return true; }
    DISCARD(c_.report(*iface.owner,
                      at,
                      sema::error::TYPE_MISMATCH,
                      fmt::format("`{}` is not an interface; an interface can only require "
                                  "interfaces",
                                  c_.ctx_.type_display_name(type))));
    return false;
}

auto comp::conformance::interface_requirements(nominal& iface)
    -> gsl::span<const interface_requirement> {
    if (const auto known{c_.requirements_.find(&iface)}; known != c_.requirements_.end()) {
        return known->second;
    }

    // Recorded before evaluating, so a requirement naming this interface back finds an answer
    c_.requirements_.emplace(&iface, std::vector<interface_requirement>{});
    const auto&                        m{*iface.owner->uir};
    std::vector<interface_requirement> types;
    for (const auto body : requirement_bodies(m, iface.inst)) {
        if (body.empty()) { continue; }
        const auto& at{m.src_of(body.back())};
        analyzer    a{c_, *iface.owner};
        a.enter(iface);
        // With no type to stand for `@This()` yet, what it lacks is asked of each implementing type
        const bool per_type{names_this(m, body)};
        const auto before{c_.speculate()};
        const auto type{a.eval_type(body, at)};
        if (!type && per_type) {
            if (!only_unmet(c_.errors_since(before))) { continue; }
            c_.abandon(before);
            types.emplace_back<interface_requirement>(
                {.type = iface.type, .at = at, .per_type = body});
            continue;
        }
        if (!type) { continue; }
        if (!check_required(iface, **type, at)) { continue; }
        types.emplace_back<interface_requirement>(
            {.type = *type, .at = at, .per_type = per_type ? body : gsl::span<const inst_id>{}});
    }

    // Evaluating may have added other interfaces, so the entry is found again
    auto& stored{c_.requirements_[&iface]};
    stored = std::move(types);
    return stored;
}

auto comp::conformance::requirements_for(nominal& iface, types::type& target)
    -> std::vector<interface_requirement> {
    return required_of(iface, target, false).found;
}

auto comp::conformance::required_of(nominal& iface, types::type& target, bool check)
    -> required_interfaces {
    const auto          known{interface_requirements(iface)};
    required_interfaces out{.found = {known.begin(), known.end()}};
    auto                context{comp::members::member_context_of(iface)};
    context.self_type = comp::impls{c_}.subject_of(target);
    // Whatever a requirement asks of the implementing type, one that implements the interface has
    const auto taken{c_.requirement_scope()};
    std::erase_if(out.found, [&](interface_requirement& required) {
        if (required.per_type.empty()) { return false; }
        analyzer a{c_, *iface.owner};
        a.enter(context);
        const auto before{c_.speculate()};
        const auto type{a.eval_type(required.per_type, required.at)};
        if (!type) {
            const auto errors{c_.errors_since(before)};
            const bool lacks{!errors.empty() && only_unmet(errors)};
            out.unmet = out.unmet || lacks;
            // Whether a type implements it may be asked of one that doesn't
            if (lacks && !check) { c_.abandon(before); }
            return true;
        }
        required.type = *type;
        return !check_required(iface, **type, required.at);
    });
    return out;
}

auto comp::conformance::comparison_of(const types::type& iface) -> stdx::option<comparison> {
    const auto n{c_.nominal_of(iface)};
    if (!n || !c_.is_prelude_source(*n->owner) || !n->declaring_decl) { return stdx::none; }
    const auto& m{*n->owner->uir};
    const auto  name{m.string(m.decl_at(*n->declaring_decl).name)};
    if (name == "PartialEquatable") { return comparison::PARTIAL_EQUATABLE; }
    if (name == "Equatable") { return comparison::EQUATABLE; }
    if (name == "PartialComparable") { return comparison::PARTIAL_COMPARABLE; }
    if (name == "Comparable") { return comparison::COMPARABLE; }
    return stdx::none;
}

auto comp::conformance::denial_of(types::type& target, types::type& iface)
    -> result<stdx::option<denial>> {
    // A stand-in has only the impls its bounds name
    if (comp::bounded_bodies{c_}.stand_in_of(target)) { return stdx::option<denial>{}; }
    // A borrow's impls are its pointee's, which don't say what the borrow itself may do
    const bool borrows{target.get_kind() == types::type_kind::REFERENCE};
    if (borrows && comp::markers{c_}.marker_of(iface)) { return stdx::option<denial>{}; }
    if (const auto bound{iface.get_data().as_opt<types::bound_t>()}) {
        return denial_of(target, bound->interface);
    }

    // A type that never implements what an interface requires never implements the interface
    std::vector<gsl::not_null<types::type*>> pending{&iface};
    std::vector<gsl::not_null<types::type*>> seen;
    while (!pending.empty()) {
        auto& wanted{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, gsl::not_null{&wanted})) { continue; }
        seen.emplace_back(&wanted);
        if (const auto by{TRY(comp::impls{c_}.denial_for(target, wanted))}) {
            return stdx::option<denial>{denial{.by = by.raw(), .interface = &wanted}};
        }
        if (const auto n{c_.nominal_of(wanted)}) {
            for (const auto& required : requirements_for(*n, target)) {
                pending.emplace_back(&types::bound_interface(*required.type));
            }
        }
    }
    return stdx::option<denial>{};
}

auto comp::conformance::denial_note(types::type& target, types::type& iface)
    -> stdx::option<diagnostic_note> {
    const auto found{denial_of(target, iface)};
    if (!found || !*found) { return stdx::none; }
    const auto& entry{*(*found)->by->entry};
    return c_.located_note(*entry.owner,
                           entry.owner->uir->src_of(entry.inst),
                           fmt::format("`{}` never implements `{}`, by this impl",
                                       c_.ctx_.type_display_name(target),
                                       c_.ctx_.type_display_name(*(*found)->interface)));
}

auto comp::conformance::implements(types::type& target, types::type& iface) -> result<bool> {
    // A stand-in implements exactly its bounds, and a type built from one what the clause says
    if (const auto info{comp::bounded_bodies{c_}.stand_in_of(target)}) {
        return std::ranges::contains(info->bounds, gsl::not_null{&iface});
    }
    if (c_.checking_bounds() &&
        std::ranges::any_of(c_.stand_in_facts_, [&](const stand_in_fact& f) {
            return f.iface.get() == &iface && types::is_same_unqualified(*f.subject, target);
        })) {
        return true;
    }

    // `!I` holds only where a negative impl says so, never for want of an impl
    if (const auto never{types::negated_interface(iface)}) {
        // What the language answers itself is never left open, so `!Copy` is the plain opposite
        if (comp::markers{c_}.is_answered(*never)) {
            return !TRY(comp::markers{c_}.holds(target, *never));
        }
        return TRY(denial_of(target, *never)).has_value();
    }

    // `I(Name = T)` holds where `I` does with each named associated type as written
    if (const auto bound{iface.get_data().as_opt<types::bound_t>()}) {
        if (!TRY(implements(target, bound->interface))) { return false; }
        return !TRY(unmet_binding(target, iface));
    }

    // Whether one type becomes another with nothing written is what storing it says
    if (const auto as{comp::conversions{c_}.made_as(iface)};
        as && as->what == comp::conversions::kind::COERCES) {
        return comp::conversions{c_}.coerces(target, *as->other);
    }

    // What may cross threads or outlive its maker is read off the type, borrows included
    if (comp::markers{c_}.marker_of(iface)) { return comp::markers{c_}.holds(target, iface); }

    // A negative impl is the answer whatever else would give the interface
    if (TRY(denial_of(target, iface))) { return false; }

    // The language's own types compare as their operators do, with no impl to find
    if (const auto level{comparison_of(iface)}) {
        const auto kind{target.get_kind()};
        const bool ordered{*level == comparison::PARTIAL_COMPARABLE ||
                           *level == comparison::COMPARABLE};
        if (types::is_integer(kind) || kind == types::type_kind::COMPTIME_INT ||
            kind == types::type_kind::BOOL || kind == types::type_kind::ENUM ||
            kind == types::type_kind::POINTER) {
            return true;
        }
        // NaN equals nothing and orders against nothing, so floats keep only the partial promises
        if (types::is_float(kind) || kind == types::type_kind::COMPTIME_FLOAT) {
            return *level == comparison::PARTIAL_EQUATABLE ||
                   *level == comparison::PARTIAL_COMPARABLE;
        }
        // `void` has one value, equal to and ordered the same as itself
        if (kind == types::type_kind::VOID_) { return true; }
        if (kind == types::type_kind::TYPE) { return !ordered; }
        if (const auto s{target.get_data().as_opt<types::slice>()}) {
            return implements(s->underlying, iface);
        }
        if (const auto a{target.get_data().as_opt<types::array>()}) {
            return implements(a->underlying, iface);
        }
        if (kind == types::type_kind::REFERENCE) {
            if (const auto pointee{types::pointee_of(target)}) {
                return implements(*pointee, iface);
            }
        }
    }

    // Each interface is asked once, so a cycle of requirements ends
    std::vector<gsl::not_null<types::type*>> pending{&iface};
    std::vector<gsl::not_null<types::type*>> seen;
    std::vector<gsl::not_null<types::type*>> bindings;
    while (!pending.empty()) {
        auto& wanted{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, gsl::not_null{&wanted})) { continue; }
        seen.emplace_back(&wanted);

        // What `J(Name = T)` binds is compared once `J` is known to be implemented
        if (wanted.get_kind() == types::type_kind::BOUND) {
            bindings.emplace_back(&wanted);
            pending.emplace_back(&types::bound_interface(wanted));
            continue;
        }

        // A required `!J` holds as it does anywhere, with nothing of its own to require
        if (types::negated_interface(wanted)) {
            if (!TRY(implements(target, wanted))) { return false; }
            continue;
        }
        const bool direct{TRY(comp::impls{c_}.impl_for(target, wanted)).has_value()};

        // A required interface the compiler answers can hold with no impl, as `Send` does
        if (!direct) {
            const auto as{comp::conversions{c_}.made_as(wanted)};
            const bool answered{comparison_of(wanted) || comp::markers{c_}.marker_of(wanted) ||
                                (as && as->what == comp::conversions::kind::COERCES)};
            const bool computed{&wanted != &iface && answered && TRY(implements(target, wanted))};
            if (!computed) { return false; }
            continue;
        }
        if (const auto n{c_.nominal_of(wanted)}) {
            const auto wants{required_of(*n, target, false)};
            if (wants.unmet) { return false; }
            for (const auto& required : wants.found) { pending.emplace_back(required.type); }
        }
    }
    for (const auto bound : bindings) {
        if (TRY(unmet_binding(target, *bound))) { return false; }
    }
    return true;
}

auto comp::conformance::unmet_binding(types::type& target, types::type& iface)
    -> result<stdx::option<std::string>> {
    const auto bound{iface.get_data().as_opt<types::bound_t>()};
    if (!bound || comp::bounded_bodies{c_}.stand_in_of(target)) {
        return stdx::option<std::string>{};
    }
    const auto n{c_.nominal_of(bound->interface)};
    ASSERT(n, "Sema declares every nominal type it reaches");
    const auto applied{TRY(comp::impls{c_}.impl_for(target, bound->interface))};
    // A type that lacks the interface has no associated types to compare
    if (!applied && !TRY(implements(target, bound->interface))) {
        return stdx::option<std::string>{};
    }
    // One only a clause promises has the associated types it binds, which matched before this
    if (!applied && c_.checking_bounds()) {
        return stdx::option<std::string>{
            fmt::format("its `{}` isn't known here", bound->names.front())};
    }
    // The `i32` a mutable array holds is the same type, where `&i32` and `&mut i32` are two
    const auto  is_same{[&](types::type& a, types::type& b) {
        const bool views{types::pointee_of(a) || a.get_kind() == types::type_kind::SLICE};
        return &a == &b || (!views && a.get_kind() == b.get_kind() &&
                            c_.ctx_.pool.with_const(a, true) == c_.ctx_.pool.with_const(b, true));
    }};
    const auto& at{n->owner->uir->src_of(n->inst)};
    for (usize i{0}; i < bound->names.size(); ++i) {
        const auto name{bound->names[i]};
        auto&      wanted{*bound->types[i]};
        const auto value{TRY(comp::dyn{c_}.associated_value(*n, applied, name, at))};
        if (c_.constants().is_type(value) && is_same(c_.constants().type_at(value), wanted)) {
            continue;
        }
        const auto have{c_.constants().is_type(value)
                            ? c_.ctx_.type_display_name(c_.constants().type_at(value))
                            : std::string{"not a type"}};
        return stdx::option<std::string>{fmt::format(
            "its `{}` is '{}', not '{}'", name, have, c_.ctx_.type_display_name(wanted))};
    }
    return stdx::option<std::string>{};
}

auto comp::conformance::declared_in(const nominal& n, std::string_view name)
    -> stdx::option<decl_id> {
    const auto& m{*n.owner->uir};
    const auto  ns{m.namespace_of(n.inst)};
    if (!ns) { return stdx::none; }
    const auto found{std::ranges::find_if(
        ns->decls, [&](decl_id decl) { return m.string(m.decl_at(decl).name) == name; })};
    return found == ns->decls.end() ? stdx::option<decl_id>{} : stdx::option<decl_id>{*found};
}

auto comp::conformance::met_by_body(const impl_instance& applied, std::string_view name) -> bool {
    return !comp::impls::written_in(*applied.entry, name) &&
           body_method_for(applied, name).has_value();
}

auto comp::conformance::body_method_for(const impl_instance& applied, std::string_view name)
    -> stdx::option<body_method> {
    if (!applied.interface) { return stdx::none; }
    const auto n{c_.nominal_of(*applied.target)};
    if (!n) { return stdx::none; }

    // Only a function counts, and only for a method the interface declares
    const auto found{declared_in(*n, name)};
    if (!found) { return stdx::none; }
    const auto& m{*n->owner->uir};
    const auto  func{declared_func(m, m.decl_at(*found))};
    const auto  iface{c_.nominal_of(*applied.interface)};
    if (!func || !iface) { return stdx::none; }
    const auto methods{comp::dyn{c_}.interface_methods(*iface)};
    if (std::ranges::none_of(methods,
                             [&](const interface_method& method) { return method.name == name; })) {
        return stdx::none;
    }
    return body_method{.owner = &*n, .decl = *found, .func = *func};
}

auto comp::conformance::shape_misfit(const nominal&          iface,
                                     const interface_method& method,
                                     const module_t&         m,
                                     inst_id                 func) -> stdx::option<misfit> {
    const auto want{shape_of_signature(*iface.owner->uir, method.func)};
    const auto got{shape_of_signature(m, func)};
    const auto iface_name{c_.ctx_.type_display_name(*iface.type)};
    if (want.has_self != got.has_self || want.count != got.count) {
        return misfit{.code = sema::error::IMPL_SIGNATURE_MISMATCH,
                      .message =
                          fmt::format("method `{}` does not match the signature required by `{}` "
                                      "(parameter count or `self` differs)",
                                      method.name,
                                      iface_name)};
    }
    if (want.has_self && !self_compatible(want.how, got.how)) {
        return misfit{.code    = sema::error::IMPL_SELF_MISMATCH,
                      .message = fmt::format(
                          "method `{}`: `self` binding is not compatible with the requirement in "
                          "`{}`",
                          method.name,
                          iface_name)};
    }
    return stdx::none;
}

auto comp::conformance::type_misfit(impl_instance&          applied,
                                    nominal&                iface,
                                    const interface_method& method,
                                    const instance&         fn) -> stdx::option<misfit> {
    const auto got{fn.type->get_data().as_opt<types::function>()};
    if (!got) { return stdx::none; }

    const auto&   im{*iface.owner->uir};
    const auto&   at{im.src_of(method.func)};
    record_reader rec{im, im.data_of(method.func).pl.extra};
    const auto    params{params_of(im, rec.body_field())};
    const auto    ret{rec.body_field()};
    analyzer      sig{c_, *iface.owner};
    const auto    before{c_.speculate()};
    const auto    restore{gsl::finally([&] { c_.abandon(before); })};
    if (method.closure) {
        auto read{comp::dyn{c_}.method_captures(iface, *method.closure, applied, stdx::none, at)};
        if (!read) { return stdx::none; }
        read->self_type = *applied.target;
        sig.enter(*read);
    } else {
        auto member{comp::members{c_}.member_context_of(iface)};
        member.self_type = *applied.target;
        sig.enter(member);
    }
    const auto eval{[&](gsl::span<const inst_id> body) -> stdx::option<types::type&> {
        const auto type{sig.eval_type(body, at)};
        if (!type) { return stdx::none; }
        return **type;
    }};
    const auto differs{[&](std::string_view what) {
        return misfit{.code = sema::error::IMPL_SIGNATURE_MISMATCH,
                      .message =
                          fmt::format("method `{}`: {} does not match the requirement in `{}`",
                                      method.name,
                                      what,
                                      c_.ctx_.type_display_name(*iface.type))};
    }};

    const usize first{shape_of_signature(im, method.func).has_self ? 1UZ : 0UZ};
    for (usize p{first}; p < params.size() && p < got->params.size(); ++p) {
        record_reader param{im, im.data_of(params[p]).pl.extra};
        param.skip_str();
        const auto wanted{eval(param.body_field())};
        if (!wanted) { break; }
        // A caller gives what the interface asks for, which the impl may not write through more
        if (!types::serves_as(*wanted, *got->params[p])) {
            return differs(fmt::format("parameter {} type", p - first + 1));
        }
    }

    // An `async fn` or `gen fn` requirement is met by one of the same kind with that output
    const auto kind{frame_kind_of(im, method.func)};
    const auto made{fn.generator};
    if (kind && (!made || made->kind != *kind)) {
        return differs(fmt::format("kind, which must be `{} fn`,", keywords_of(*kind)));
    }
    const auto& compared{kind && made ? *made->yields : got->return_type};
    if (const auto wanted{eval(ret)}; wanted && !types::serves_as(compared, *wanted)) {
        return differs("return type");
    }
    return stdx::none;
}

auto comp::conformance::check_regions(impl_instance&          applied,
                                      const nominal&          iface,
                                      const interface_method& method,
                                      const unit&             u,
                                      const source&           at) -> void {
    const auto member{comp::impls{c_}.impl_member(applied, method.name, at)};
    const auto ref{member && *member ? (*member)->as_opt<function_ref>() : stdx::none};
    if (!ref || !ref->fn->bindings.empty()) { return; }
    const auto&        fn{*ref->fn};
    comp::region_slots regions{c_};
    // The types were found to be the same, so only what the two say of them can differ
    const auto  given{regions.signature_of(fn)};
    const auto  required{regions.signature_of(comp::written_signature{
        .owner     = iface.owner,
        .func      = method.func,
        .params    = {fn.params.begin(), fn.params.end()},
        .result    = fn.generator ? fn.generator->type.get() : fn.return_type.get(),
        .infers    = fn.infers_return || fn.generator,
        .output    = fn.generator && !fn.infers_return
                         ? stdx::option<const types::type&>{*fn.generator->yields}
                         : stdx::none,
        .self_type = *applied.target,
        .any_self  = true,
    })};
    const auto& m{*u.uir};
    const auto  name{[&](usize param) {
        record_reader rec{m, m.data_of(given.params[param].inst).pl.extra};
        return rec.str_field();
    }};
    const auto  shown{c_.ctx_.type_display_name(*iface.type)};
    const auto  declared{[&] {
        return c_.located_note(*iface.owner,
                               iface.owner->uir->src_of(method.func),
                               fmt::format("`{}` declares `{}` here", shown, method.name));
    }};
    for (usize i{0}; i < given.params.size() && i < required.params.size(); ++i) {
        const auto& mine{given.params[i]};
        const auto& theirs{required.params[i]};
        // Any `&mut self` of an interface's may be changed by a call through it
        const auto&   of{*iface.owner->uir};
        record_reader param{of, of.data_of(theirs.inst).pl.extra};
        param.skip_str().skip_body().skip_body();
        const bool generic{(param.u32_field() & flags::PARAM_SELF) != 0 && theirs.type &&
                           !theirs.type->is_constant() &&
                           theirs.type->get_kind() == types::type_kind::REFERENCE};
        if (generic) { continue; }
        const auto& gives{fn.generator && !fn.infers_return ? *fn.generator->yields
                                                            : *fn.return_type};
        const bool  is_slice{theirs.type && theirs.type->get_kind() == types::type_kind::SLICE};
        // The interface's own signature has no body to check it with
        if (theirs.on_success && (!is_slice || !regions.may_fail(gives))) {
            c_.report_borrow(*iface.owner,
                             iface.owner->uir->src_of(theirs.inst),
                             sema::error::ILLEGAL_ATTRIBUTE,
                             "`@[releases(.on_success)]` goes on a slice, in a method that returns "
                             "a `Result` or an `Option`");
            continue;
        }
        const bool freed{theirs.ends_contents && theirs.on_success && !mine.on_success};
        const bool says{theirs.ends_contents && !freed &&
                        (theirs.invalidates || !mine.invalidates)};
        if (!mine.ends_contents || says) { continue; }
        // A slice is freed, where anything else may only be changed
        const bool slice{mine.type && mine.type->get_kind() == types::type_kind::SLICE};
        if (slice && !mine.invalidates) {
            c_.report_borrow(
                u,
                at,
                sema::error::UNMARKED_INVALIDATES,
                fmt::format("`{}` {} `{}`, which `{}` doesn't say, so a call through it can't "
                            "know; mark it `{}` there",
                            method.name,
                            freed             ? "frees"
                            : mine.on_success ? "may free"
                                              : "frees",
                            name(i),
                            shown,
                            mine.on_success ? "@[releases(.on_success)]" : "@[releases]"),
                {declared()});
            continue;
        }
        c_.report_borrow(
            u,
            at,
            sema::error::UNMARKED_INVALIDATES,
            fmt::format("`{}` ends what was borrowed from inside `{}`, which `{}` doesn't say, so "
                        "a call through it can't know; mark it `@[invalidates]` there",
                        method.name,
                        name(i),
                        shown),
            {declared()});
    }

    const auto misfit{comp::region_slots::unmet_requirement(given, required)};
    if (!misfit) { return; }
    c_.report_borrow(
        u,
        at,
        sema::error::UNDECLARED_OUTLIVES,
        misfit->kept_by
            ? fmt::format("`{}` keeps what `{}` borrows in `{}`, which `{}` doesn't say, so a call "
                          "through it can't know",
                          method.name,
                          name(misfit->param),
                          name(*misfit->kept_by),
                          shown)
            : fmt::format("The result of `{}` borrows from `{}`, which `{}` doesn't say, so a call "
                          "through it can't know",
                          method.name,
                          name(misfit->param),
                          shown),
        {declared()});
}

auto comp::conformance::check_written_twice(impl_instance& applied, const body_method& own)
    -> void {
    const auto& m{*own.owner->owner->uir};
    const auto& d{m.decl_at(own.decl)};
    const auto  name{m.string(d.name)};
    const auto  iface{c_.nominal_of(*applied.interface)};
    const auto  written{comp::impls::written_in(*applied.entry, name)};
    const auto  methods{comp::dyn{c_}.interface_methods(*iface)};
    const auto  method{std::ranges::find(methods, name, &interface_method::name)};
    ASSERT(written && method != methods.end(), "the impl writes a method of its interface");
    if (shape_misfit(*iface, *method, m, own.func)) { return; }

    // A signature asking about the interface gets here before its own types are known
    if (comp::decls{c_}.member_in_progress(*own.owner, own.decl)) {
        c_.twins_.emplace_back<compilation::method_twin>({.applied = &applied, .own = own});
        return;
    }

    // Its own mistakes are reported where it's analyzed for itself
    const auto before{c_.speculate()};
    const auto member{comp::decls{c_}.analyze_member(*own.owner, own.decl, source{*d.node})};
    c_.abandon(before);
    if (!member) { return; }
    const auto fn{member->as_opt<function_ref>()};
    if (fn && type_misfit(applied, *iface, *method, *fn->fn)) { return; }
    // A `comptime` parameter makes it another function than one the interface asks for without
    if (!fn && !comp::generics::is_generic(*iface->owner, method->func)) { return; }
    report_written_twice(applied, *written, *own.owner->owner, own.decl);
}

auto comp::conformance::met_by_own_methods(impl_instance& applied) -> bool {
    const auto iface{applied.interface ? c_.nominal_of(*applied.interface) : stdx::none};
    if (!iface) { return false; }
    const auto& im{*iface->owner->uir};
    for (const bool types : {true, false}) {
        const auto items{associated_items(im, iface->inst, types)};
        if (!std::ranges::all_of(items, &associated_item::defaulted)) { return false; }
    }

    bool any{false};
    for (const auto& method : comp::dyn{c_}.interface_methods(*iface)) {
        const auto own{body_method_for(applied, method.name)};
        if (!own) {
            if (is_bodyless(im, method.func)) { return false; }
            continue;
        }
        const auto& m{*own->owner->owner->uir};
        if (shape_misfit(*iface, method, m, own->func) ||
            comp::decls{c_}.member_in_progress(*own->owner, own->decl)) {
            return false;
        }

        // Its own mistakes are reported where it's analyzed for itself
        const auto before{c_.speculate()};
        const auto member{comp::decls{c_}.analyze_member(
            *own->owner, own->decl, source{*m.decl_at(own->decl).node})};
        c_.abandon(before);
        const auto fn{member ? member->as_opt<function_ref>() : stdx::none};
        if (!fn || type_misfit(applied, *iface, method, *fn->fn)) { return false; }
        any = true;
    }
    return any;
}

auto comp::conformance::check_deferred_twins() -> void {
    for (usize i{0}; i < c_.twins_.size(); ++i) {
        const auto twin{c_.twins_[i]};
        check_written_twice(*twin.applied, twin.own);
    }
    c_.twins_.clear();
}

auto comp::conformance::check_conformance(impl_instance& applied) -> void {
    if (!applied.interface) { return; }
    const auto iface{c_.nominal_of(*applied.interface)};
    if (!iface) { return; }

    const auto& u{*applied.entry->owner};
    const auto& m{*u.uir};
    const auto& im{*iface->owner->uir};
    const auto& site{m.src_of(applied.entry->inst)};
    const auto  iface_name{c_.ctx_.type_display_name(*applied.interface)};
    const auto  target_name{c_.ctx_.type_display_name(*applied.target)};
    const auto  ns{comp::impls::block_of(*applied.entry)};
    const auto  written{
        [&](std::string_view name) { return comp::impls::written_in(*applied.entry, name); }};

    // A derive brings the impls its interface requires along, but not what they bind, nor a `!J`
    const bool derived{is_derived(*applied.entry)};
    if (applied.interface) {
        for (const auto& required : required_of(*iface, *applied.target, true).found) {
            const bool denies{types::negated_interface(*required.type).has_value()};
            if (derived && !denies && required.type->get_kind() != types::type_kind::BOUND) {
                continue;
            }
            // `J(Name = T)` asks for an impl of `J`, and then for what it binds
            auto&      wanted{types::bound_interface(*required.type)};
            const auto impls{c_.impls_of(*applied.target, wanted)};
            if (!impls) { break; }
            const auto requires_note{
                c_.located_note(*iface->owner,
                                required.at,
                                fmt::format("`{}` requires `{}` here",
                                            iface_name,
                                            c_.ctx_.type_display_name(*required.type)))};
            if (impls->empty() && derived && !denies) { continue; }
            if (!impls->empty()) {
                const auto unmet{unmet_binding(*applied.target, *required.type)};
                if (!unmet || !*unmet) { continue; }
                DISCARD(c_.report(u,
                                  site,
                                  sema::error::MISSING_REQUIRED_IMPL,
                                  fmt::format("`{}` implements `{}`, which requires `{}`, but {}",
                                              target_name,
                                              iface_name,
                                              c_.ctx_.type_display_name(*required.type),
                                              **unmet),
                                  requires_note));
                continue;
            }

            // The language's own types meet the comparison interfaces with no impl to find
            if (const auto met{implements(*applied.target, *required.type)}; !met || *met) {
                continue;
            }
            const auto required_name{c_.ctx_.type_display_name(wanted)};
            if (const auto never{denial_note(*applied.target, wanted)}) {
                DISCARD(c_.report(u,
                                  site,
                                  sema::error::IMPL_CONTRADICTS_NEGATIVE,
                                  fmt::format("`{}` can't implement `{}`, which requires `{}`",
                                              target_name,
                                              iface_name,
                                              required_name),
                                  never));
                continue;
            }
            // What the compiler answers from a type's parts is explained by the part in the way
            const auto shape{comp::markers{c_}.explained(*applied.target, wanted)};
            if (shape && *shape) {
                DISCARD(c_.report(u,
                                  site,
                                  sema::error::MISSING_REQUIRED_IMPL,
                                  fmt::format("`{}` implements `{}`, which requires `{}`: {}",
                                              target_name,
                                              iface_name,
                                              required_name,
                                              **shape),
                                  requires_note));
                continue;
            }
            DISCARD(
                c_.report(u,
                          site,
                          sema::error::MISSING_REQUIRED_IMPL,
                          fmt::format("`{}` implements `{}`, which requires `{}`; add `impl {} for "
                                      "{}{}`",
                                      target_name,
                                      iface_name,
                                      required_name,
                                      required_name,
                                      target_name,
                                      types::negated_interface(wanted) ? " {}" : ""),
                          requires_note));
        }
    }

    // A written block can take the method as its interface declares it
    const auto stub_for{[&](std::string_view name) {
        std::vector<diagnostic_fix> fixes;
        const auto                  block{site.as_opt<ast::node_id>()};
        if (auto fix{block && !derived
                         ? sema::impl_stub_fix(*u.source, *block, *iface->owner->source, name)
                         : stdx::none}) {
            fixes.emplace_back(std::move(*fix));
        }
        return fixes;
    }};
    const auto methods{comp::dyn{c_}.interface_methods(*iface)};
    for (const auto& method : methods) {
        const auto written_decl{written(method.name)};
        const auto body{body_method_for(applied, method.name)};
        const auto own{written_decl ? stdx::none : body};
        if (!written_decl && !own) {
            if (is_bodyless(im, method.func)) {
                DISCARD(c_.report(u,
                                  site,
                                  sema::error::MISSING_IMPL_METHOD,
                                  derived ? fmt::format("`{}` can't be derived: method `{}` has no "
                                                        "default",
                                                        iface_name,
                                                        method.name)
                                          : fmt::format("`{}` does not implement `{}`: missing "
                                                        "method `{}`",
                                                        target_name,
                                                        iface_name,
                                                        method.name),
                                  stdx::none,
                                  stub_for(method.name)));
            }
            continue;
        }

        // A function from the target's own body is checked, and reported, in its module
        const auto& mu{own ? *own->owner->owner : u};
        const auto& mm{*mu.uir};
        const auto& d{mm.decl_at(own ? own->decl : *written_decl)};
        const auto  func{declared_func(mm, d)};
        if (!func) { continue; }
        // One with no `self` would be a constant that holds the function type it spells
        if (is_bodyless(mm, *func)) {
            DISCARD(c_.report(mu,
                              mm.src_of(*func),
                              sema::error::FUNCTION_DECLARATION_MISSING_BODY,
                              std::string{messages::METHOD_WITHOUT_BODY}));
            continue;
        }
        const source method_src{*d.node};
        auto         wrong{shape_misfit(*iface, method, mm, *func)};
        if (!wrong) {
            const auto member{comp::impls{c_}.impl_member(applied, method.name, method_src)};
            const auto fn{member && *member ? (*member)->as_opt<function_ref>() : stdx::none};
            // The types are compared where both spell them plainly, the method's own not generic
            if (fn) { wrong = type_misfit(applied, *iface, method, *fn->fn); }
        }
        if (wrong) {
            // Taking the default instead would hide a mistyped override, so the impl says so
            const auto keeps_both{
                own ? stdx::option<diagnostic_note>{c_.located_note(
                          u,
                          site,
                          fmt::format("this impl takes `{}` from `{}`; write one here to keep both",
                                      method.name,
                                      target_name))}
                    : stdx::none};
            DISCARD(c_.report(mu, method_src, wrong->code, std::move(wrong->message), keeps_both));
            continue;
        }
        if (written_decl && body) { check_written_twice(applied, *body); }
        check_regions(applied, *iface, method, mu, method_src);
    }

    // Every required associated type is bound by the impl or defaulted by the interface
    const auto types{associated_items(im, iface->inst, true)};
    const auto consts{associated_items(im, iface->inst, false)};
    for (const auto& item : types) {
        if (item.defaulted || written(item.name)) { continue; }
        DISCARD(c_.report(
            u,
            site,
            sema::error::MISSING_IMPL_METHOD,
            derived ? fmt::format("`{}` can't be derived: associated type `{}` has no default",
                                  iface_name,
                                  item.name)
                    : fmt::format("`{}` does not implement `{}`: associated type `{}` is not bound",
                                  target_name,
                                  iface_name,
                                  item.name)));
    }

    // A static `let mut` may hold the impl's state, but nothing else outside the interface
    if (!ns) { return; }
    for (const auto decl : ns->decls) {
        const auto& d{m.decl_at(decl)};
        const auto  name{m.string(d.name)};
        const bool  item{std::ranges::contains(methods, name, &interface_method::name) ||
                         std::ranges::contains(types, name, &associated_item::name) ||
                         std::ranges::contains(consts, name, &associated_item::name) ||
                         d.has(decl_flags::MUT)};
        if (item) { continue; }
        DISCARD(
            c_.report(u,
                      site,
                      sema::error::UNKNOWN_IMPL_MEMBER,
                      fmt::format("`{}` is not a member of interface `{}`; put unrelated items in "
                                  "an inherent `impl {}` block",
                                  name,
                                  iface_name,
                                  target_name),
                      gated_member_note(*iface, name)));
    }
}

auto comp::conformance::gated_member_note(const nominal& iface, std::string_view name) const
    -> stdx::option<diagnostic_note> {
    const auto& tree{iface.owner->source->ast};
    const auto  node{iface.owner->uir->src_of(iface.inst).as_opt<ast::node_id>()};
    const auto  written{node ? tree.get_as_opt<ast::interface_expr>(*node) : stdx::none};
    if (!written) { return stdx::none; }

    // A member the source has and the interface doesn't was left out by a `@cfg`
    stdx::option<ast::node_id> found;
    const auto                 look{[&](const auto& members) {
        for (const auto& member : members) {
            if (tree.get_as<ast::identifier_expr>(member.name).name == name) {
                found = ast::node_id{member.name};
            }
        }
    }};
    look(written->assoc_types);
    look(written->assoc_consts);
    look(written->methods);
    if (!found) { return stdx::none; }
    return c_.located_note(*iface.owner,
                           source{*found},
                           fmt::format("a `@cfg` leaves `{}` out of the interface here", name));
}

} // namespace ghoti::sema::analysis
