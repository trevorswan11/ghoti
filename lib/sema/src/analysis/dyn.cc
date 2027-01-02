#include "dyn.hh"

#include <algorithm>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arguments.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "calls.hh"
#include "conformance.hh"
#include "default_args.hh"
#include "drops.hh"
#include "entry.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "init.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "unwrap.hh"
#include "where.hh"

namespace ghoti::sema::analysis {

namespace {

// Where a `dyn` value keeps its object's and its vtable's address
constexpr u64 DYN_DATA_FIELD{0};
constexpr u64 DYN_VTABLE_FIELD{1};

// The `dyn I` a pointer or reference points at, if it points at one
[[nodiscard]] auto dyn_behind(const types::type& t) -> stdx::option<types::type&> {
    const auto pointee{types::pointee_of(t)};
    if (!pointee || pointee->get_kind() != types::type_kind::DYN) { return stdx::none; }
    return *pointee;
}

} // namespace

auto comp::dyn::interface_methods(const nominal& iface) -> std::vector<interface_method> {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(iface.inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            rec.skip_str().skip_body().skip_body();
        }
    }

    std::vector<interface_method> methods;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto name{rec.str_field()};
        const auto access{access_in(rec.u32_field())};
        const auto signature{rec.body_field()};
        const auto attrs{rec.body_field()};
        const auto yielded{signature.empty() || m.tag_of(signature.back()) != tag::yield
                               ? stdx::none
                               : as_inst(m.data_of(signature.back()).un.operand)};
        if (!yielded) { continue; }

        // A method reading an associated item is a closure over it
        if (m.tag_of(*yielded) == tag::closure) {
            record_reader closure{m, m.data_of(*yielded).pl.extra};
            const auto    func{as_inst(*closure.ref_field())};
            if (!func) { continue; }
            methods.emplace_back<interface_method>({.name    = name,
                                                    .func    = *func,
                                                    .closure = *yielded,
                                                    .attrs   = attrs,
                                                    .access  = access});
            continue;
        }

        methods.emplace_back<interface_method>(
            {.name = name, .func = *yielded, .attrs = attrs, .access = access});
    }

    return methods;
}

auto comp::dyn::release_symbol(types::type& of, const unit& user, const source& use)
    -> result<std::string> {
    // Nothing drops one where the module declaring what does isn't loaded
    if (!c_.prelude_unit()) { return std::string{}; }
    analyzer   asks{c_, user};
    const auto decl{TRY(c_.prelude_decl("release_of", user, use))};
    const auto held{TRY(asks.prelude_constant(decl, of, use))};
    // A generic body is checked for types that no one knows how to drop
    const auto release{option_payload(c_.constants(), held)};
    const auto symbol{release ? known_as<std::string>(c_.constants(), *release) : stdx::none};
    return symbol ? *symbol : std::string{};
}

auto comp::dyn::vtable_for(impl_instance& applied) -> result<std::string_view> {
    const auto iface{c_.nominal_of(*applied.interface)};
    // One made before gives its methods to whoever asks now, if only a probe had them
    const auto reuse{[&](std::string_view symbol) -> result<std::string_view> {
        if (c_.probe_reached_.empty()) { return symbol; }
        for (const auto& method : interface_methods(*iface)) {
            const auto member{TRY(comp::impls{c_}.impl_member(
                applied, method.name, applied.entry->owner->uir->src_of(applied.entry->inst)))};
            if (member) { c_.reach_again(*member); }
        }
        return symbol;
    }};
    if (applied.vtable) { return reuse(*applied.vtable); }
    if (const auto made{c_.sealed_vtables_.find(&applied)}; made != c_.sealed_vtables_.end()) {
        return reuse(made->second);
    }

    // Every method goes in the vtable, so each one's body is analyzed now
    const auto& impl_unit{*applied.entry->owner}; // The coercion asking may be in another module
    const auto& at_impl{impl_unit.uir->src_of(applied.entry->inst)};

    // A parameterized impl's vtable is named for the instance it serves
    mod::dyn_vtable vtable{.symbol = applied.prefix.empty()
                                         ? fmt::format("__vtable.{}", c_.vtables_++)
                                         : fmt::format("__vtable.{}", applied.prefix),
                           .slots  = {}};
    // It starts as a `ValueTable`, but for the numbers, which are filled in once they are known
    vtable.slots.resize(mod::dyn_vtable::HEADER);
    vtable.slots.front() = TRY(release_symbol(*applied.target, impl_unit, at_impl));
    analyzer measures{c_, impl_unit};
    if (TRY(measures.is_measurable(*applied.target, at_impl))) {
        vtable.object.emplace(*applied.target);
    }
    for (const auto& method : interface_methods(*iface)) {
        const auto member{TRY(comp::impls{c_}.impl_member(applied, method.name, at_impl))};
        const auto fn{member ? member->as_opt<function_ref>() : stdx::none};
        // A `dyn` may be built before anything checked the impl, so a gap is reported here too
        if (!fn) {
            return c_.report(impl_unit,
                             at_impl,
                             sema::error::MISSING_IMPL_METHOD,
                             fmt::format("`{}` does not implement `{}`: missing method `{}`",
                                         c_.ctx_.type_display_name(*applied.target),
                                         c_.ctx_.type_display_name(*applied.interface),
                                         method.name));
        }

        TRY(comp::entry{c_}.reject_tracked_value(*fn->fn, impl_unit, at_impl));
        TRY(where{measures}.require_met(*fn->fn, at_impl));
        c_.request_body(*fn->fn);
        vtable.slots.emplace_back(fn->fn->symbol);
    }

    // Then the vtable of each interface it requires
    for (const auto& required : comp::conformance{c_}.interface_requirements(*iface)) {
        std::string table;
        auto&       wanted{types::bound_interface(*required.type)};
        if (const auto impl{TRY(comp::impls{c_}.impl_for(*applied.target, wanted))}) {
            table = std::string{TRY(vtable_for(*impl))};
        }
        vtable.slots.emplace_back(std::move(table));
    }

    // A sealed impl's vtable is this analysis's own, as the program it is emitted for is
    if (applied.sealed) {
        const auto made{c_.sealed_vtables_.emplace(&applied, vtable.symbol).first};
        root_source().dyn_vtables.emplace_back(std::move(vtable));
        return std::string_view{c_.lasting_name(made->second)};
    }
    applied.vtable.emplace(vtable.symbol);
    root_source().dyn_vtables.emplace_back(std::move(vtable));
    return std::string_view{*applied.vtable};
}

namespace {

// The requirement indices from `iface` to the nearest interface `wanted` accepts
template <typename Wanted>
[[nodiscard]] auto requirement_path(compilation& comp, nominal& iface, Wanted&& wanted)
    -> stdx::option<std::vector<usize>> {
    // Search depth first in requirement order
    struct frame {
        gsl::not_null<nominal*> iface;
        usize                   next{0};
    };
    std::vector<frame>                                          stack;
    std::vector<usize>                                          path; // per frame above the first
    ankerl::unordered_dense::set<gsl::not_null<const nominal*>> searched;

    // The index of a requirement of `n` that `wanted` accepts, else `n` is searched deeper later
    const auto enter{[&](nominal& n) -> stdx::option<usize> {
        const auto required{comp::conformance{comp}.interface_requirements(n)};
        for (usize k{0}; k < required.size(); ++k) {
            const auto r{comp.nominal_of(types::bound_interface(*required[k].type))};
            if (r && wanted(*r)) { return k; }
        }
        searched.insert(&n);
        stack.template emplace_back<frame>({.iface = &n});
        return stdx::none;
    }};

    if (const auto hit{enter(iface)}) { return std::vector<usize>{*hit}; }
    while (!stack.empty()) {
        auto&      top{stack.back()};
        const auto required{comp::conformance{comp}.interface_requirements(*top.iface)};
        while (top.next < required.size()) {
            const auto r{comp.nominal_of(types::bound_interface(*required[top.next].type))};
            if (r && !searched.contains(&*r)) { break; }
            ++top.next;
        }
        if (top.next == required.size()) {
            stack.pop_back();
            if (!path.empty()) { path.pop_back(); }
            continue;
        }

        const auto k{top.next++};
        path.emplace_back(k);
        if (const auto hit{enter(*comp.nominal_of(types::bound_interface(*required[k].type)))}) {
            path.emplace_back(*hit);
            return path;
        }
    }
    return stdx::none;
}

} // namespace

auto comp::dyn::is_builtin_unit(const unit& u) const -> bool {
    return c_.ctx_.modules.has_builtin_module() &&
           u.source.get() == &c_.ctx_.modules.builtin_module();
}

auto comp::dyn::method_requirement_path(nominal& iface, std::string_view name)
    -> stdx::option<std::vector<usize>> {
    return requirement_path(c_, iface, [&](nominal& n) {
        return std::ranges::contains(interface_methods(n), name, &interface_method::name);
    });
}

auto comp::dyn::interface_requirement_path(nominal& iface, const types::type& wanted)
    -> stdx::option<std::vector<usize>> {
    return requirement_path(c_, iface, [&](nominal& n) { return n.type.get() == &wanted; });
}

auto comp::dyn::declares_associated_items(const nominal& iface) -> bool {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(iface.inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();

    // With no associated types to read past, the next list is the associated constants
    if (rec.count() != 0) { return true; }
    return rec.count() != 0;
}

auto comp::dyn::defaults_every_associated_item(const nominal& iface) -> bool {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(iface.inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            rec.skip_str().skip_body();
            if (rec.body_field().empty()) { return false; }
        }
    }

    return true;
}

auto comp::dyn::associated_value(nominal&                     iface,
                                 stdx::option<impl_instance&> applied,
                                 std::string_view             name,
                                 const source&                use) -> result<ip::index> {
    const auto& owner{*iface.owner};
    if (applied) {
        if (const auto member{TRY(comp::impls{c_}.impl_member(*applied, name, use))}) {
            if (const auto index{member->as_opt<ip::index>()}) { return *index; }
            return c_.report(owner,
                             use,
                             sema::error::TYPE_MISMATCH,
                             fmt::format("'{}' is a method, not an associated constant", name));
        }
    }

    return associated_default(
        iface,
        applied.transform([](const impl_instance& a) -> types::type& { return *a.target; }),
        name);
}

auto comp::dyn::associated_default(nominal&                   iface,
                                   stdx::option<types::type&> self,
                                   std::string_view           name) -> result<ip::index> {
    // It is read in the interface's own module
    const auto&   owner{*iface.owner};
    const auto&   m{*owner.uir};
    record_reader rec{m, m.data_of(iface.inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto item{rec.str_field()};
            rec.skip_body();
            const auto fallback{rec.body_field()};
            if (item != name || fallback.empty()) { continue; }
            analyzer a{c_, owner};
            a.enter(member_context{.captures      = iface.captures,
                                   .pack_captures = iface.pack_captures,
                                   .self_type     = self,
                                   .scope         = iface});
            const auto& at{m.src_of(fallback.back())};
            if (list == 0) { return TRY(a.eval_type(fallback, at))->get_ip_index(); }
            const auto value{TRY(a.eval_comptime(fallback))};
            if (const auto index{value.as_opt<ip::index>()}) { return *index; }
            return c_.report(owner,
                             at,
                             sema::error::COMPTIME_EVALUATION_FAILED,
                             "An associated constant's default must be known at compile time");
        }
    }

    return c_.report(owner,
                     m.src_of(iface.inst),
                     sema::error::TYPE_MISMATCH,
                     fmt::format("Associated item '{}' has no default, so only an impl gives it a "
                                 "value",
                                 name));
}

auto comp::dyn::method_captures(nominal&                          iface,
                                inst_id                           closure,
                                stdx::option<impl_instance&>      applied,
                                stdx::option<const types::dyn_t&> bound,
                                const source&                     use) -> result<member_context> {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(closure).pl.extra};
    rec.skip_ref();
    member_context member;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto outer{as_inst(*rec.ref_field())};
        rec.skip_u32();
        const auto name{rec.str_field()};

        // A name from around the interface is one of the interface's own captures
        if (outer && m.tag_of(*outer) == tag::capture) {
            const auto slot{m.data_of(*outer).un.aux};
            if (std::ranges::contains(iface.pack_captures, slot)) {
                member.pack_captures.emplace_back(i);
            }
            member.captures.emplace_back(iface.captures[slot]);
            continue;
        }
        if (outer && m.tag_of(*outer) == tag::own_type) {
            member.captures.emplace_back(iface.type->get_ip_index());
            continue;
        }

        // An associated type the `dyn` binds is that binding, any other its default
        if (bound) {
            const auto& names{
                bound->interface.get_data().as<types::interface_t>().assoc_type_names};
            const auto at{static_cast<usize>(std::ranges::find(names, name) - names.begin())};
            if (at < names.size() && at < bound->assoc_bindings.size()) {
                member.captures.emplace_back(bound->assoc_bindings[at]->get_ip_index());
                continue;
            }
        }
        member.captures.emplace_back(TRY(associated_value(iface, applied, name, use)));
    }

    return member;
}

auto comp::dyn::root_source() -> mod::module_t& {
    for (const auto& u : c_.units()) {
        if (u.source.get() == c_.prog_.root.get()) { return *u.source; }
    }

    // Never a parent's module, which this analysis doesn't write
    ASSERT(c_.inherited_units_ < c_.units_.size(), "an analysis has a unit of its own");
    return *c_.units_[c_.inherited_units_]->source;
}

auto dyn_objects::from_required(types::type& iface, std::string_view name, bool alone)
    -> std::string {
    const auto n{a_.comp_.nominal_of(iface)};
    if (!n) { return {}; }
    for (const auto& required : comp::conformance{a_.comp_}.requirements_for(*n, iface)) {
        const auto& has{types::bound_interface(*required.type)};
        const auto  is{has.get_data().as_opt<types::interface_t>()};
        if (!is || !std::ranges::contains(is->assoc_type_names, name)) { continue; }
        const auto shown{a_.comp_.ctx().type_display_name(has)};
        // A `dyn` is of one interface, so another has to say it
        if (alone) {
            return fmt::format(" of its own; it is `{0}`'s, which an interface that requires "
                               "`{0}({1} = ...)` binds",
                               shown,
                               name);
        }
        return fmt::format(" of its own; it is `{}`'s, which `{} + {}({} = ...)` binds",
                           shown,
                           a_.comp_.ctx().type_display_name(iface),
                           shown,
                           name);
    }
    return {};
}

auto dyn_objects::assoc_bindings(inst_id inst, std::string_view what) -> result<bound_interface> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    auto&       iface{*TRY(a_.resolve_type(*rec.ref_field(), src))};

    // Associated types are bound by name, a later binding of one replacing it
    bound_interface bound{.iface = &iface};
    const auto      count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto name{rec.str_field()};
        const auto type_ref{*rec.ref_field()};
        const auto at{
            as_inst(type_ref).transform([&](inst_id t) { return a_.src_of(t); }).value_or(src)};
        bound.bindings.emplace_back(name, TRY(a_.resolve_type(type_ref, at)));
    }

    const auto& ctx{a_.comp_.ctx()};
    if (iface.get_kind() != types::type_kind::INTERFACE) {
        if (iface.is_poison()) { return stdx::err{stop::POISON}; }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("{} requires an interface; found `{}`",
                                           what,
                                           ctx.type_display_name(iface)));
    }

    const auto& names{iface.get_data().as<types::interface_t>().assoc_type_names};
    for (const auto& [name, type] : bound.bindings) {
        if (!std::ranges::contains(names, name)) {
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::DYN_UNBOUND_ASSOC,
                                   fmt::format("`{}` has no associated type `{}`{}",
                                               ctx.type_display_name(iface),
                                               name,
                                               from_required(iface, name, what == "`dyn`")));
        }
    }

    return bound;
}

auto dyn_objects::analyze_bound_type(inst_id inst) -> result<operand> {
    const auto bound{TRY(assoc_bindings(inst, "A bound with associated types"))};
    auto&      iface{*bound.iface};

    // Kept in interface order under the interface's own names, so equal bounds intern alike
    std::vector<std::string_view>            names;
    std::vector<gsl::not_null<types::type*>> types;
    const auto                               latest_first{std::views::reverse(bound.bindings)};
    for (const auto name : iface.get_data().as<types::interface_t>().assoc_type_names) {
        const auto written{std::ranges::find(latest_first, name, &bound_interface::binding::first)};
        if (written == latest_first.end()) { continue; }
        names.emplace_back(name);
        types.emplace_back(written->second);
    }
    return a_.interned_type(a_.comp_.ctx().get_bound(iface, names, types));
}

auto dyn_objects::analyze_negated_type(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    auto&       iface{*TRY(a_.resolve_type(a_.mod().data_of(inst).un.operand, src))};
    if (iface.get_kind() != types::type_kind::INTERFACE) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("`!` names an interface a type never implements, and "
                                           "`{}` isn't one",
                                           a_.comp_.ctx().type_display_name(iface)));
    }
    return a_.interned_type(a_.comp_.ctx().get_negated(iface));
}

auto dyn_objects::analyze_dyn_type(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    const auto  written_bound{TRY(assoc_bindings(inst, "`dyn`"))};
    auto&       iface{*written_bound.iface};
    const auto& bound{written_bound.bindings};

    auto&      ctx{a_.comp_.ctx()};
    const auto n{a_.comp_.nominal_of(iface)};
    ASSERT(n, "Sema declares every nominal type it reaches");
    const auto& names{iface.get_data().as<types::interface_t>().assoc_type_names};
    const auto  iface_name{ctx.type_display_name(iface)};

    // A call through a `dyn` passes only a pointer, so no method may take `self` by value
    std::vector<gsl::not_null<nominal*>> reached{n.get()};
    for (usize i{0}; i < reached.size(); ++i) {
        for (const auto& required :
             comp::conformance{a_.comp_}.interface_requirements(*reached[i])) {
            if (!required.per_type.empty()) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::DYN_BY_VALUE_SELF,
                    fmt::format("`{}` is not `dyn`-safe: it requires an interface made from "
                                "`@This()`, which is another one for each implementing type",
                                iface_name));
            }
            const auto more{a_.comp_.nominal_of(types::bound_interface(*required.type))};
            if (more && !comp::dyn{a_.comp_}.is_builtin_unit(*more->owner) &&
                !std::ranges::contains(reached, gsl::not_null{more.get()})) {
                reached.emplace_back(more.get());
            }
        }
    }
    for (const auto checked : reached) {
        const auto& im{*checked->owner->uir};
        for (const auto& method : comp::dyn{a_.comp_}.interface_methods(*checked)) {
            // Each impl's `async fn` or `gen fn` has a frame type of its own, which no vtable holds
            if (const auto kind{frame_kind_of(im, method.func)}) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::DYN_BY_VALUE_SELF,
                    fmt::format("`{}` is not `dyn`-safe: method `{}` is a `{} fn`, "
                                "whose frame each impl sizes differently",
                                iface_name,
                                method.name,
                                keywords_of(*kind)));
            }
            const auto shape{shape_of_signature(im, method.func)};
            if (shape.has_self && shape.how == ast::type_modifier::modifier::VALUE) {
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::DYN_BY_VALUE_SELF,
                    fmt::format("`{}` is not `dyn`-safe: method `{}` passes `self`, "
                                "`@This()`, or an unbound associated type by value",
                                iface_name,
                                method.name));
            }
        }
    }

    // Each associated type is bound as written, else to its default
    const auto written{[&](std::string_view name) -> stdx::option<types::type&> {
        for (const auto& [bound_name, type] : std::views::reverse(bound)) {
            if (bound_name == name) { return *type; }
        }

        return stdx::none;
    }};
    const bool every_bound{
        std::ranges::all_of(names, [&](auto name) { return written(name).has_value(); })};
    if (!every_bound && comp::dyn{a_.comp_}.declares_associated_items(*n) &&
        !comp::dyn{a_.comp_}.defaults_every_associated_item(*n)) {
        for (const auto& item : associated_items(*n->owner->uir, n->inst, true)) {
            if (item.defaulted || written(item.name)) { continue; }
            return a_.comp_.report(a_.u_,
                                   src,
                                   sema::error::DYN_UNBOUND_ASSOC,
                                   fmt::format("`&dyn {}` needs associated type `{}` bound: write "
                                               "`dyn {}({} = ...)`",
                                               iface_name,
                                               item.name,
                                               iface_name,
                                               item.name));
        }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("`&dyn {}` needs a default for each associated "
                                           "constant, which a `dyn` can't take from an impl",
                                           iface_name));
    }

    const auto bindings{ctx.pool.get_many_unsafe(names.size())};
    for (usize i{0}; i < names.size(); ++i) {
        if (const auto type{written(names[i])}) {
            bindings[i] = &*type;
            continue;
        }

        const auto value{TRY(comp::dyn{a_.comp_}.associated_value(*n, stdx::none, names[i], src))};
        bindings[i] = &a_.comp_.constants().type_at(value);
    }

    return a_.interned_type(ctx.get_dyn(iface, bindings));
}

auto dyn_objects::comptime_dyn_object(const operand& op) -> stdx::option<ip::index> {
    // One read from compile-time memory, as a field of a struct there, is what the memory holds
    const auto memory{op.as_opt<comptime_place>()};
    const auto known{memory ? a_.comptime_value(a_.load_comptime(*memory)) : a_.comptime_value(op)};
    if (!known || a_.comp_.constants().is_type(*known)) { return stdx::none; }
    const auto dyn{known_as<ip::dyn_value>(a_.comp_.constants(), *known)};
    return dyn ? dyn->object : stdx::none;
}

auto dyn_objects::comptime_dyn_table(const operand& op, u64 slot) -> stdx::option<std::string> {
    const auto known{a_.comptime_value(op)};
    if (!known || a_.comp_.constants().is_type(*known)) { return stdx::none; }
    const auto dyn{known_as<ip::dyn_value>(a_.comp_.constants(), *known)};
    if (!dyn || dyn->object || dyn->data_symbol.empty()) { return stdx::none; }
    const auto& tables{comp::dyn{a_.comp_}.root_source().dyn_vtables};
    const auto  table{std::ranges::find(tables, dyn->vtable_symbol, &mod::dyn_vtable::symbol)};

    const auto slot_idx{static_cast<usize>(slot)};
    if (table == tables.end() || slot_idx >= table->slots.size() ||
        table->slots[slot_idx].empty()) {
        return stdx::none;
    }
    return table->slots[slot_idx];
}

auto dyn_objects::runtime_dyn(const ip::dyn_value& dyn, types::type& type, const source& src)
    -> result<gir::value> {
    if (dyn.object) {
        const auto built{TRY(coerce_to_dyn(operand{*dyn.object}, type, src))};
        return a_.as_runtime(*built, src);
    }

    // A global's `dyn` reads the global where it lives
    auto&      ctx{a_.comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(types::type_kind::OPAQUE))};
    const auto data{a_.builder_.emit_global_addr(dyn.data_symbol, opaque_ptr, true)};
    return fat_dyn(gir::value{data, opaque_ptr}, dyn.vtable_symbol, type);
}

auto dyn_objects::check_inherited(types::type&  object_type,
                                  types::type&  dyn,
                                  types::type&  concrete,
                                  const source& src) -> result<void> {
    comp::impls                              impls{a_.comp_};
    std::vector<gsl::not_null<types::type*>> pending{&dyn};
    std::vector<gsl::not_null<types::type*>> seen;
    while (!pending.empty()) {
        auto& from{*pending.back()};
        pending.pop_back();
        if (std::ranges::contains(seen, gsl::not_null{&from})) { continue; }
        seen.emplace_back(&from);
        const auto iface{a_.comp_.nominal_of(from.get_data().as<types::dyn_t>().interface)};
        ASSERT(iface, "Sema declares every nominal type it reaches");
        const auto required{comp::conformance{a_.comp_}.interface_requirements(*iface)};
        const std::vector<interface_requirement> all{required.begin(), required.end()};
        for (const auto& one : all) {
            auto&      wanted{types::bound_interface(*one.type)};
            const auto n{a_.comp_.nominal_of(wanted)};
            if (!n || comp::dyn{a_.comp_}.is_builtin_unit(*n->owner)) { continue; }
            const auto applied{TRY(impls.impl_for(concrete, wanted))};
            if (!applied) { continue; }
            auto& seen_as{
                *types::pointee_of(*TRY(super_dyn_type(object_type, from, *one.type, src)))};
            const auto& bound{seen_as.get_data().as<types::dyn_t>().assoc_bindings};
            const auto& names{wanted.get_data().as<types::interface_t>().assoc_type_names};
            for (usize i{0}; i < bound.size() && i < names.size(); ++i) {
                const auto given{
                    TRY(comp::dyn{a_.comp_}.associated_value(*n, *applied, names[i], src))};
                if (given == bound[i]->get_ip_index()) { continue; }
                const auto& ctx{a_.comp_.ctx()};
                return a_.comp_.report(
                    a_.u_,
                    src,
                    sema::error::TYPE_MISMATCH,
                    fmt::format("'{}' binds '{}' of '{}' to '{}', and a '{}' calls it as '{}'",
                                ctx.type_display_name(concrete),
                                names[i],
                                ctx.type_display_name(wanted),
                                ctx.type_display_name(a_.comp_.constants().type_at(given)),
                                ctx.type_display_name(dyn),
                                ctx.type_display_name(*bound[i])));
            }
            pending.emplace_back(&seen_as);
        }
    }
    return {};
}

auto dyn_objects::coerce_to_dyn(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    const auto dyn{dyn_behind(target)};
    if (!dyn) { return stdx::option<operand>{}; }
    const auto& from{a_.type_of(op)};
    // A builtin type an impl gives the interface becomes a `dyn` like a nominal one
    const auto concrete{types::pointee_of(from)};
    if (!concrete) { return stdx::option<operand>{}; }

    // A `dyn` of an interface requiring the target's becomes one of the target's
    if (concrete->get_kind() == types::type_kind::DYN) {
        auto&      wanted{dyn->get_data().as<types::dyn_t>().interface};
        const auto from_iface{
            a_.comp_.nominal_of(concrete->get_data().as<types::dyn_t>().interface)};
        if (&wanted == &concrete->get_data().as<types::dyn_t>().interface || !from_iface ||
            (!target.is_constant() && !target.is_poly() &&
             (from.is_constant() || from.is_poly()))) {
            return stdx::option<operand>{};
        }
        const auto path{comp::dyn{a_.comp_}.interface_requirement_path(*from_iface, wanted)};
        if (!path) { return stdx::option<operand>{}; }
        const auto upcast{TRY(upcast_dyn(op, *path, src))};
        // The upcast keeps the source's pointer kind and mutability, which the target may relax
        if (&a_.type_of(upcast) == &target) { return stdx::option<operand>{upcast}; }
        return stdx::option<operand>{TRY(a_.coerce_to(upcast, target, src, {}))};
    }
    // A read-only pointer never becomes one that writes, so `&T` doesn't give a `&mut dyn`
    if (!target.is_constant() && !target.is_poly() && (from.is_constant() || from.is_poly())) {
        return stdx::option<operand>{};
    }

    auto&      iface{dyn->get_data().as<types::dyn_t>().interface};
    const auto applied{TRY(comp::impls{a_.comp_}.impl_for(*concrete, iface))};
    // A pointer's type alone admits any aggregate, so the missing impl is reported here
    if (!applied) {
        const auto& ctx{a_.comp_.ctx()};
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' does not implement '{}', so it can't become a '{}'",
                        ctx.type_display_name(*concrete),
                        ctx.type_display_name(iface),
                        ctx.type_display_name(target)),
            comp::conformance{a_.comp_}.denial_note(*concrete, iface));
    }

    // Each associated type the `dyn` pins must be the one the impl binds
    const auto& bound{dyn->get_data().as<types::dyn_t>().assoc_bindings};
    const auto& names{iface.get_data().as<types::interface_t>().assoc_type_names};
    if (!bound.empty()) {
        const auto iface_nominal{a_.comp_.nominal_of(iface)};
        ASSERT(iface_nominal, "Sema declares every nominal type it reaches");
        for (usize i{0}; i < bound.size() && i < names.size(); ++i) {
            const auto given{
                TRY(comp::dyn{a_.comp_}.associated_value(*iface_nominal, *applied, names[i], src))};
            if (given == bound[i]->get_ip_index()) { continue; }
            const auto& ctx{a_.comp_.ctx()};
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("'{}' binds '{}' to '{}', so it isn't a '{}'",
                            ctx.type_display_name(*concrete),
                            names[i],
                            ctx.type_display_name(a_.comp_.constants().type_at(given)),
                            ctx.type_display_name(*dyn)));
        }
    }

    TRY(check_inherited(target, *dyn, *concrete, src));

    // A global's address and its vtable are both symbols, so the pair is a constant
    if (a_.is_comptime()) {
        const auto known{a_.comptime_value(op)};
        const auto address{known ? known_as<ip::address_value>(a_.comp_.constants(), *known)
                                 : stdx::none};
        const bool memory{known && known_is<ip::memory_value>(a_.comp_.constants(), *known)};
        if (!memory && !address) { return a_.comp_.needs_runtime(a_.u_, src); }

        // A value with no symbol of its own is kept whole, its calls dispatched to the impl
        const auto vtable{TRY(comp::dyn{a_.comp_}.vtable_for(*applied))};
        const bool symbolic{address && !address->symbol.empty()};
        // Methods take the object by reference, whichever way its address was written
        auto&       object_type{a_.comp_.ctx().get_reference(from.get_key().get_mut(), *concrete)};
        const auto  object{a_.comp_.constants().intern(
            ip::value_data{a_.comp_.constants().value_at(*known).data}, object_type)};
        std::string data_symbol{symbolic ? address->symbol : std::string{}};
        return stdx::option<operand>{a_.comp_.constants().intern(
            ip::dyn_value{.data_symbol   = std::move(data_symbol),
                          .vtable_symbol = std::string{vtable},
                          .object        = symbolic ? stdx::none : stdx::option<ip::index>{object}},
            target)};
    }

    const auto vtable{TRY(comp::dyn{a_.comp_}.vtable_for(*applied))};
    TRY(a_.require_runtime(src));
    return stdx::option<operand>{operand{fat_dyn(TRY(a_.as_runtime(op, src)), vtable, target)}};
}

auto dyn_objects::fat_dyn(const gir::value& data, std::string_view vtable, types::type& target)
    -> gir::value {
    // `{ data, vtable }` is built in a slot typed by the bare `dyn`, then read out
    auto&      dyn{*dyn_behind(target)};
    auto&      ctx{a_.comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(types::type_kind::OPAQUE))};
    const auto table{a_.builder_.emit_global_addr(std::string{vtable}, opaque_ptr, true)};
    const auto slot{a_.builder_.emit_alloca(dyn)};
    const auto data_at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {a_.usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    a_.builder_.emit_store(gir::value{data_at, opaque_ptr}, gir::value{data.data, opaque_ptr})
        .is_initializer = true;
    const auto table_at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {a_.usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    a_.builder_.emit_store(gir::value{table_at, opaque_ptr}, gir::value{table, opaque_ptr})
        .is_initializer = true;
    return gir::value{a_.builder_.emit_load(gir::value{slot, dyn}, target), target};
}

auto dyn_objects::fat_dyn_with(const gir::value& data, const gir::value& table, types::type& target)
    -> gir::value {
    auto&      dyn{*dyn_behind(target)};
    auto&      ctx{a_.comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(types::type_kind::OPAQUE))};
    const auto slot{a_.builder_.emit_alloca(dyn)};
    const auto data_at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {a_.usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    a_.builder_.emit_store(gir::value{data_at, opaque_ptr}, gir::value{data.data, opaque_ptr})
        .is_initializer = true;
    const auto table_at{a_.builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {a_.usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    a_.builder_.emit_store(gir::value{table_at, opaque_ptr}, gir::value{table.data, opaque_ptr})
        .is_initializer = true;
    return gir::value{a_.builder_.emit_load(gir::value{slot, dyn}, target), target};
}

auto dyn_objects::super_dyn_type(types::type&  object_type,
                                 types::type&  from,
                                 types::type&  required,
                                 const source& src) -> result<gsl::not_null<types::type*>> {
    auto&      ctx{a_.comp_.ctx()};
    auto&      iface{types::bound_interface(required)};
    const auto n{a_.comp_.nominal_of(iface)};
    ASSERT(n, "Sema declares every nominal type it reaches");

    // An associated type is what the requirement binds, else the `dyn` by name, else its default
    const auto& names{iface.get_data().as<types::interface_t>().assoc_type_names};
    const auto& from_dyn{from.get_data().as<types::dyn_t>()};
    const auto& from_names{from_dyn.interface.get_data().as<types::interface_t>().assoc_type_names};
    const auto  bindings{ctx.pool.get_many_unsafe(names.size())};
    const auto  fixed{required.get_data().as_opt<types::bound_t>()};
    for (usize i{0}; i < names.size(); ++i) {
        if (fixed) {
            const auto at{std::ranges::find(fixed->names, names[i])};
            if (at != fixed->names.end()) {
                bindings[i] = fixed->types[static_cast<usize>(at - fixed->names.begin())];
                continue;
            }
        }
        const auto at{std::ranges::find(from_names, names[i])};
        const auto index{static_cast<usize>(at - from_names.begin())};
        if (at != from_names.end() && index < from_dyn.assoc_bindings.size()) {
            bindings[i] = from_dyn.assoc_bindings[index];
            continue;
        }
        const auto value{TRY(comp::dyn{a_.comp_}.associated_value(*n, stdx::none, names[i], src))};
        bindings[i] = &a_.comp_.constants().type_at(value);
    }

    auto&      dyn{ctx.get_dyn(iface, bindings)};
    const auto mut{object_type.is_constant() ? types::mut::CONSTANT
                   : object_type.is_poly()   ? types::mut::POLY
                                             : types::mut::MUTABLE};
    if (object_type.get_kind() == types::type_kind::REFERENCE) {
        return &ctx.get_reference(mut, dyn);
    }
    return &ctx.get_pointer(mut, dyn);
}

auto dyn_objects::upcast_dyn(const operand& object, gsl::span<const usize> path, const source& src)
    -> result<operand> {
    auto current{object};
    for (const auto step : path) {
        auto&       object_type{a_.type_of(current)};
        auto&       dyn{*dyn_behind(object_type)};
        const auto& iface_type{dyn.get_data().as<types::dyn_t>().interface};
        const auto  iface{a_.comp_.nominal_of(iface_type)};
        ASSERT(iface, "Sema declares every nominal type it reaches");
        const auto required{comp::conformance{a_.comp_}.interface_requirements(*iface)};
        ASSERT(step < required.size(), "an upcast path follows the requirements");
        auto& super{types::bound_interface(*required[step].type)};
        auto& target{*TRY(super_dyn_type(object_type, dyn, *required[step].type, src))};

        // A requirement the language computes, as `Equatable` for an integer, has no vtable
        const auto super_n{a_.comp_.nominal_of(super)};
        if (!super_n || comp::dyn{a_.comp_}.is_builtin_unit(*super_n->owner)) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("`dyn {}` can't reach `{}` through its vtable, as "
                            "the language computes that interface for some types",
                            a_.comp_.ctx().type_display_name(iface_type),
                            a_.comp_.ctx().type_display_name(super)));
        }

        // A `dyn` built at compile time keeps its object, which becomes the other `dyn` itself
        if (const auto held{comptime_dyn_object(current)}) {
            const auto made{TRY(coerce_to_dyn(operand{*held}, target, src))};
            ASSERT(made, "a compile-time `dyn`'s object implements what its interface requires");
            current = *made;
            continue;
        }

        // One over a global keeps the global, and its vtable names the table of the requirement
        const auto index{
            mod::dyn_vtable::HEADER +
            static_cast<u64>(comp::dyn{a_.comp_}.interface_methods(*iface).size() + step)};
        if (const auto table{comptime_dyn_table(current, index)}) {
            auto fixed{*known_as<ip::dyn_value>(a_.comp_.constants(), *a_.comptime_value(current))};
            current = a_.comp_.constants().intern(
                ip::dyn_value{.data_symbol = std::move(fixed.data_symbol), .vtable_symbol = *table},
                target);
            continue;
        }

        TRY(a_.require_runtime(src));
        const auto loaded{TRY(load_dyn_entry(current, dyn, index, src))};
        current = operand{fat_dyn_with(loaded.data, loaded.entry, target)};
    }
    return current;
}

auto dyn_objects::dyn_interface(types::type& t) -> stdx::option<types::type&> {
    const auto dyn{dyn_behind(t)};
    if (!dyn) { return stdx::none; }
    return dyn->get_data().as<types::dyn_t>().interface;
}

auto dyn_objects::call_dyn(inst_id              call,
                           const operand&       object,
                           std::string_view     name,
                           gsl::span<const ref> args,
                           const source&        src) -> result<stdx::option<operand>> {
    const auto& fat_type{a_.type_of(object)};
    const auto  dyn{dyn_behind(fat_type)};
    if (!dyn) { return stdx::option<operand>{}; }

    auto&      iface_type{dyn->get_data().as<types::dyn_t>().interface};
    const auto iface{a_.comp_.nominal_of(iface_type)};
    ASSERT(iface, "Sema declares every nominal type it reaches");

    const auto methods{comp::dyn{a_.comp_}.interface_methods(*iface)};
    const auto slot{std::ranges::find(methods, name, &interface_method::name)};
    if (slot == methods.end()) {
        // A method of an interface it requires is called through that interface's `dyn`
        if (const auto path{comp::dyn{a_.comp_}.method_requirement_path(*iface, name)}) {
            const auto upcast{TRY(upcast_dyn(object, *path, src))};
            return call_dyn(call, upcast, name, args, src);
        }
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNDECLARED_IDENTIFIER,
                               fmt::format("Type '{}' has no field named '{}'",
                                           a_.comp_.ctx().type_display_name(fat_type),
                                           name));
    }

    // A sealed method is only called from where its interface lets it be
    if (!a_.comp_.ctx().modules.reaches(slot->access, *iface->owner->source, *a_.u_.source)) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::SEALED_METHOD,
            fmt::format("`{}` is a sealed interface method and is not callable here", name));
    }

    TRY(drops{a_}.check_direct_call(*iface->type, name, src));

    // A `dyn` built at compile time keeps its object, so the call goes straight to the impl
    if (const auto held{comptime_dyn_object(object)}) {
        const auto& pool{a_.comp_.constants()};
        auto&       concrete{*types::pointee_of(*pool.value_at(*held).type)};
        const auto  applied{TRY(comp::impls{a_.comp_}.impl_for(concrete, iface_type))};
        ASSERT(applied, "a compile-time `dyn` was built from its impl");
        std::vector<operand> values;
        values.emplace_back(*held);
        for (const auto arg : args) { values.emplace_back(TRY(a_.resolve_value(arg, src))); }
        // One that leaves defaults off goes to what fills them in for the type it is
        const auto member{TRY(comp::impls{a_.comp_}.impl_member(*applied, name, src))};
        const auto method{member ? member->as_opt<function_ref>() : stdx::none};
        if (method && values.size() < method->fn->params.size()) {
            if (const auto helper{TRY(comp::default_args{a_.comp_}.helper_of(
                    *applied, *slot, *method->fn, values.size(), a_.u_, src))}) {
                return stdx::option<operand>{
                    TRY(calls{a_}.call_with(*helper, std::move(values), src, false))};
            }
        }
        return stdx::option<operand>{
            TRY(unwrap{a_}.call_impl_method(*applied, name, std::move(values), src))};
    }

    // The method's parameter and return types come from the interface's own signature
    const auto& owner{*iface->owner};
    const auto& m{*owner.uir};
    const auto  named{std::ranges::find(methods, name, &interface_method::name)};
    if (named != methods.end() && lists_discardable(m, named->attrs)) {
        a_.discardable_calls_.insert(call);
    }
    if (named != methods.end() && lists_attribute(m, named->attrs, ast::attribute_kind::RELEASES)) {
        a_.releasing_calls_.insert(call);
    }

    record_reader rec{m, m.data_of(slot->func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    // Its `self` isn't among the arguments
    for (const auto place : params_marked(m, slot->func, flags::PARAM_RELEASES)) {
        if (place > 0 && place <= args.size()) { a_.note_released_argument(args[place - 1]); }
    }

    // The method's `self`, if it takes one
    using self_modifier = ast::type_modifier::modifier;
    const auto self_how{[&] -> stdx::option<self_modifier> {
        if (params.empty()) { return stdx::none; }
        record_reader p{m, m.data_of(params.front()).pl.extra};
        p.skip_str().skip_body().skip_body();
        const auto bits{p.u32_field()};
        const auto modifier{static_cast<self_modifier>(p.u32_field())};
        if ((bits & flags::PARAM_SELF) == 0) { return stdx::none; }
        return modifier;
    }()};

    // A method that writes through `self` needs a `dyn` that may write
    if (self_how && (*self_how == self_modifier::MUT_REF || *self_how == self_modifier::MUT_PTR) &&
        (fat_type.is_constant() || fat_type.is_poly())) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ASSIGNMENT_TO_CONST,
            fmt::format("`{}` takes `{}`, which a read-only '{}' can't give",
                        name,
                        *self_how == self_modifier::MUT_REF ? "&mut self" : "^mut self",
                        a_.comp_.ctx().type_display_name(fat_type)));
    }

    // A `mut?` method takes its mutability from the receiver's type, which `dyn` erases
    const bool poly_self{
        self_how && (*self_how == self_modifier::POLY_REF || *self_how == self_modifier::POLY_PTR)};
    if (poly_self) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_POLY_MUTABILITY,
                               fmt::format("`{}` takes a `mut?` parameter, so it can't be called "
                                           "through `dyn {}`",
                                           name,
                                           a_.comp_.ctx().type_display_name(iface_type)));
    }

    analyzer       sig{a_.comp_, owner};
    member_context member;
    if (slot != methods.end() && slot->closure) {
        member = TRY(comp::dyn{a_.comp_}.method_captures(
            *iface, *slot->closure, stdx::none, dyn->get_data().as<types::dyn_t>(), src));
        sig.enter(member);
    }

    const auto given{args.size() + 1};
    const bool fills{given < params.size() && fills_defaults(m, slot->func, given)};
    const bool variadic{is_variadic(m, slot->func)};
    if (params.size() != given && !fills && (!variadic || given < params.size())) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ARITY_MISMATCH,
                               wrong_count(counted_arguments(m, slot->func), args.size()));
    }

    TRY(a_.require_runtime(src));
    const auto index{mod::dyn_vtable::HEADER + static_cast<u64>(slot - methods.begin())};
    const auto loaded{[&] -> result<dyn_entry> {
        if (const auto found{a_.dyn_entries_.find(call)}; found != a_.dyn_entries_.end()) {
            return found->second;
        }

        // What fills defaults in is given the `dyn` itself
        if (fills) { return dyn_entry{.data = TRY(a_.as_runtime(object, src)), .entry = {}}; }
        return load_dyn_entry(object, *dyn, index, src);
    }()};
    if (!loaded) { return stdx::err{loaded.error()}; }
    std::vector<gir::value>   values;
    std::vector<types::type*> param_types{fills ? &a_.type_of(object) : &loaded->data.type.value()};
    values.emplace_back(loaded->data);
    // A later type may ask a parameter's type but never its value, `self`'s included
    sig.bind(params[0], operand{gir::value{gir::local_id{}, *param_types.front()}});
    for (usize i{0}; i < args.size(); ++i) {
        if (i + 1 >= params.size()) {
            const auto extra{TRY(a_.resolve_value(args[i], src))};
            values.emplace_back(TRY(calls{a_}.variadic_argument(extra, src)));
            continue;
        }
        record_reader p{m, m.data_of(params[i + 1]).pl.extra};
        p.skip_str();
        auto& param_type{*TRY(sig.signature_type(p.body_field(), m.src_of(params[i + 1])))};
        sig.bind(params[i + 1], operand{gir::value{gir::local_id{}, param_type}});
        param_types.emplace_back(&param_type);
        const use_site site{
            .what = use_site::kind::ARGUMENT, .arg_index = i + 1, .callee = slot->name};
        const auto arg{TRY(calls{a_}.argument_for(param_type, args[i], site, src))};
        const auto coerced{TRY(a_.coerce_to(arg, param_type, src, site))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }

    auto& ret_type{*TRY(sig.signature_type(ret, m.src_of(slot->func)))};
    if (self_how) { a_.receiver_uses_.insert_or_assign(call, *self_how); }
    std::vector<gsl::not_null<const types::type*>> seen{&fat_type};
    for (usize i{1}; i < param_types.size(); ++i) { seen.emplace_back(param_types[i]); }
    for (const auto left_off : params | std::views::drop(given)) {
        record_reader p{m, m.data_of(left_off).pl.extra};
        p.skip_str();
        auto& type{*TRY(sig.signature_type(p.body_field(), m.src_of(left_off)))};
        sig.bind(left_off, operand{gir::value{gir::local_id{}, type}});
        seen.emplace_back(&type);
    }
    a_.required_calls_.insert_or_assign(call,
                                        required_call{.owner     = &owner,
                                                      .func      = slot->func,
                                                      .params    = std::move(seen),
                                                      .result    = &ret_type,
                                                      .self_type = dyn.get()});

    if (fills) {
        member.self_type = *dyn;
        auto&                helper{comp::default_args{a_.comp_}.helper_through(
            *iface, *slot, {param_types.begin(), param_types.end()}, ret_type, std::move(member))};
        std::vector<operand> given_values{values.begin(), values.end()};
        // The interface says what the call may do, as for one that writes every argument
        const auto outer{std::exchange(a_.calling_, stdx::none)};
        const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
        a_.dyn_helpers_.insert_or_assign(call, &helper);
        return stdx::option<operand>{
            TRY(calls{a_}.call_with(helper, std::move(given_values), src, false))};
    }

    // The entry is called as the method's own signature, taking the data pointer as `self`
    auto&      ctx{a_.comp_.ctx()};
    const auto span{ctx.pool.get_many_unsafe(param_types.size())};
    std::ranges::copy(param_types, span.begin());
    auto&      fn_type{ctx.get_function(span, ret_type, variadic, conv_of(m, slot->func), false)};
    const auto result{a_.builder_.emit_indirect_call(
        gir::value{loaded->entry.data, fn_type}, std::move(values), ret_type)};
    if (!result) { return stdx::option<operand>{a_.void_value()}; }
    return stdx::option<operand>{operand{gir::value{*result, ret_type}}};
}

auto dyn_objects::load_dyn_entry(const operand& object,
                                 types::type&   dyn,
                                 u64            index,
                                 const source&  src) -> result<dyn_entry> {
    auto&      ctx{a_.comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(types::type_kind::OPAQUE))};
    const auto spilled{TRY(spill_dyn(object, dyn, src))};
    const auto data_at{
        a_.builder_.emit_get_element_ptr(spilled, {a_.usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    const auto table_at{a_.builder_.emit_get_element_ptr(
        spilled, {a_.usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    const auto data{a_.builder_.emit_load(gir::value{data_at, opaque_ptr}, opaque_ptr)};
    const auto table{a_.builder_.emit_load(gir::value{table_at, opaque_ptr}, opaque_ptr)};
    // A null `^dyn I` has no table to read
    if (a_.type_of(object).get_kind() == types::type_kind::POINTER) {
        TRY(a_.check_not_null(gir::value{data, opaque_ptr}, src));
    }
    // The table is an array of code pointers
    auto&      table_ptr{ctx.get_pointer(types::mut::CONSTANT, opaque_ptr)};
    const auto entry_at{a_.builder_.emit_get_element_ptr(
        gir::value{table, table_ptr}, {a_.usize_constant(index)}, opaque_ptr)};
    const auto entry{a_.builder_.emit_load(gir::value{entry_at, opaque_ptr}, opaque_ptr)};
    return dyn_entry{.data = gir::value{data, opaque_ptr}, .entry = gir::value{entry, opaque_ptr}};
}

auto dyn_objects::spill_dyn(const operand& object, types::type& dyn, const source& src)
    -> result<gir::value> {
    // A field holding the `dyn` is read from where it lives
    const auto fat{TRY([&] -> result<gir::value> {
        if (const auto p{object.as_opt<place>()}) { return a_.read(*p, src); }
        return a_.as_runtime(object, src);
    }())};
    const auto spilled{a_.builder_.emit_alloca(dyn)};
    a_.builder_.emit_store(gir::value{spilled, dyn}, fat);
    return gir::value{spilled, dyn};
}

auto dyn_objects::builtin_dyn_cast(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 1, 2, src));
    if (args.size() == 1) { return cast_ref{inst}; }
    const auto target_at{a_.arg_src(src, 0).value_or(src)};
    return dyn_cast_to(*TRY(a_.resolve_type(args[0], target_at)),
                       false,
                       target_at,
                       args[1],
                       a_.arg_src(src, 1).value_or(src),
                       src);
}

auto dyn_objects::dyn_cast_to(types::type&  target,
                              bool          inferred,
                              const source& target_at,
                              ref           object_ref,
                              const source& object_at,
                              const source& src) -> result<operand> {
    auto&       ctx{a_.comp_.ctx()};
    const auto  object{TRY(a_.resolve(object_ref, object_at))};
    const auto& from{a_.type_of(object)};
    const auto  dyn{dyn_behind(from)};
    if (!dyn) {
        return a_.comp_.report(
            a_.u_,
            object_at,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@dynCast` source must be a `&dyn I` / `^dyn I`; found `{}`",
                        ctx.type_display_name(from)));
    }

    // An inferred cast finds its concrete type in the `Option(&T)` the context wants
    if (inferred) { TRY(a_.comp_.require_fields(a_.u_, target_at, target)); }
    const auto wanted{[&] -> stdx::option<types::type&> {
        if (!inferred) { return stdx::none; }
        const auto ut{target.get_data().as_opt<types::union_t>()};
        if (!ut || ut->is_untagged) { return stdx::none; }
        const auto some{std::ranges::find(ut->field_names, "some")};
        if (some == ut->field_names.end()) { return stdx::none; }
        auto& held{ut->type_at(static_cast<usize>(some - ut->field_names.begin()))};
        if (held.get_kind() != types::type_kind::REFERENCE) { return stdx::none; }
        return held;
    }()};
    const auto concrete{[&] -> stdx::option<types::type&> {
        if (!inferred) { return target; }
        return wanted ? types::pointee_of(*wanted) : stdx::none;
    }()};
    if (!concrete) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("`@dynCast` gives an `Option(&T)`, not a `{}`; write "
                                           "`@dynCast(T, w)`",
                                           ctx.type_display_name(target)));
    }

    // The object a `dyn` erased is a concrete type, never another `dyn`
    auto& iface{dyn->get_data().as<types::dyn_t>().interface};
    if (concrete->get_kind() == types::type_kind::DYN) {
        return a_.comp_.report(
            a_.u_,
            target_at,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@dynCast` recovers the concrete type behind a `dyn`, not "
                        "`{}`; a `dyn` becomes one of an interface it requires "
                        "by coercion",
                        ctx.type_display_name(*concrete)));
    }

    // A type with no impl of the interface is never behind the `dyn`
    const auto applied{TRY(comp::impls{a_.comp_}.impl_for(*concrete, iface))};
    if (!applied) {
        // `@dynCast(^T, w)` was the old form, which named the pointer and not the type
        const auto pointee{types::pointee_of(*concrete)};
        const bool old_form{pointee && pointee->get_kind() != types::type_kind::DYN &&
                            (concrete->get_kind() == types::type_kind::POINTER ||
                             concrete->get_kind() == types::type_kind::REFERENCE) &&
                            TRY(comp::impls{a_.comp_}.impl_for(*pointee, iface))};
        return a_.comp_.report(a_.u_,
                               target_at,
                               sema::error::TYPE_MISMATCH,
                               old_form
                                   ? fmt::format("`@dynCast` takes the concrete type and gives an "
                                                 "`Option(&T)`; write `@dynCast({}, w)`",
                                                 ctx.type_display_name(*pointee))
                                   : fmt::format("`{}` does not implement `{}`, so a `{}` never "
                                                 "holds one",
                                                 ctx.type_display_name(*concrete),
                                                 ctx.type_display_name(iface),
                                                 ctx.type_display_name(from)));
    }

    // The reference keeps the source's mutability or gives up writing when the context only reads
    const auto  mutability{from.is_poly()       ? types::mut::CONSTANT | types::mut::POLY
                           : from.is_constant() ? types::mut::CONSTANT
                                                : types::mut::mutability_modifiers{}};
    const bool  reads_only{wanted && wanted->is_constant() && !wanted->is_poly()};
    auto&       held{ctx.get_reference(reads_only ? types::mut::CONSTANT : mutability, *concrete)};
    auto&       option{*TRY(a_.option_of(held, src))};
    const auto& ut{option.get_data().as<types::union_t>()};
    const auto  variant{[&](std::string_view name) {
        return static_cast<usize>(std::ranges::find(ut.field_names, name) - ut.field_names.begin());
    }};

    // A `dyn` known at compile time names its vtable, so the answer is known too
    const auto known{a_.comptime_value(object)};
    if (const auto fixed{known && !a_.comp_.constants().is_type(*known)
                             ? known_as<ip::dyn_value>(a_.comp_.constants(), *known)
                             : stdx::none}) {
        const auto vtable{TRY(comp::dyn{a_.comp_}.vtable_for(*applied))};
        auto       made{TRY([&] -> result<operand> {
            if (fixed->vtable_symbol != vtable) {
                return initializers{a_}.union_of(option, variant("none"), a_.void_value(), src);
            }
            // The object is the address it was built from, or the global it names
            const auto payload{
                fixed->object
                    ? *fixed->object
                    : a_.comp_.constants().intern(
                          ip::address_value{.symbol = fixed->data_symbol, .pointee = {}}, held)};
            return initializers{a_}.union_of(option, variant("some"), operand{payload}, src);
        }())};
        if (!inferred) { return made; }
        return a_.coerce_to(made, target, src, {.what = use_site::kind::STORE});
    }

    TRY(a_.require_runtime(src));
    // A `dyn` holds a `T` exactly when its vtable is the one `T`'s program-wide impl made
    auto&      opaque_ptr{ctx.get_pointer(types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(types::type_kind::OPAQUE))};
    auto&      bool_type{a_.builtin(types::type_kind::BOOL)};
    const auto vtable{TRY(comp::dyn{a_.comp_}.vtable_for(*applied))};
    const auto spilled{TRY(spill_dyn(object, *dyn, src))};
    const auto data_at{
        a_.builder_.emit_get_element_ptr(spilled, {a_.usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    const auto table_at{a_.builder_.emit_get_element_ptr(
        spilled, {a_.usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    const auto table{gir::value{a_.builder_.emit_load(gir::value{table_at, opaque_ptr}, opaque_ptr),
                                opaque_ptr}};
    const auto expected{gir::value{
        a_.builder_.emit_global_addr(std::string{vtable}, opaque_ptr, true), opaque_ptr}};
    const auto holds{gir::value{
        a_.builder_.emit_binary(gir::instruction_kind::EQ, table, expected, bool_type), bool_type}};

    const auto slot{a_.builder_.emit_alloca(option)};
    const auto some_seg{a_.new_segment()};
    const auto none_seg{a_.new_segment()};
    const auto done{a_.new_segment()};
    a_.builder_.emit_cond_goto(holds, some_seg, none_seg);

    a_.switch_to(some_seg);
    const auto data{gir::value{a_.builder_.emit_load(gir::value{data_at, opaque_ptr}, held), held}};
    const auto some{TRY(
        a_.as_runtime(TRY(initializers{a_}.union_of(option, variant("some"), data, src)), src))};
    a_.builder_.emit_store(gir::value{slot, option}, some);
    a_.emit_goto(done);

    a_.switch_to(none_seg);
    const auto none{TRY(a_.as_runtime(
        TRY(initializers{a_}.union_of(option, variant("none"), a_.void_value(), src)), src))};
    a_.builder_.emit_store(gir::value{slot, option}, none);
    a_.emit_goto(done);

    a_.switch_to(done);
    auto result{gir::value{a_.builder_.emit_load(gir::value{slot, option}, option), option}};
    if (!inferred) { return result; }
    return a_.coerce_to(result, target, src, {.what = use_site::kind::STORE});
}

auto dyn_objects::builtin_value_table(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 1, 1, src));
    const auto  at{a_.arg_src(src, 0).value_or(src)};
    const auto  object{TRY(a_.resolve_value(args[0], at))};
    const auto& given{a_.type_of(object)};
    const auto  dyn{dyn_behind(given)};
    if (!dyn) {
        return a_.comp_.report(a_.u_,
                               at,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("`@valueTable` takes a `&dyn I` / `^dyn I`; found `{}`",
                                           a_.comp_.ctx().type_display_name(given)));
    }
    // One built at compile time still knows its object's type
    if (const auto held{comptime_dyn_object(object)}) {
        const auto& pool{a_.comp_.constants()};
        return operand{TRY(a_.value_table_of(*types::pointee_of(*pool.value_at(*held).type), src))};
    }
    // One over a global names its vtable, which knows the type of its object
    if (const auto known{a_.is_comptime() ? a_.comptime_value(object) : stdx::none}) {
        const auto  fixed{known_as<ip::dyn_value>(a_.comp_.constants(), *known)};
        const auto& tables{comp::dyn{a_.comp_}.root_source().dyn_vtables};
        const auto  made{
            fixed ? std::ranges::find(tables, fixed->vtable_symbol, &mod::dyn_vtable::symbol)
                  : tables.end()};
        if (made != tables.end() && made->object) {
            return operand{TRY(a_.value_table_of(
                a_.comp_.constants().type_at(made->object->get_ip_index()), src))};
        }
    }
    TRY(a_.require_runtime(src));
    auto& table{*TRY(a_.comp_.prelude_type("ValueTable", a_.u_, src))};
    auto& to_table{a_.comp_.ctx().get_pointer(types::mut::CONSTANT, table)};
    // The vtable starts with it
    const auto spilled{TRY(spill_dyn(object, *dyn, src))};
    const auto table_at{
        a_.builder_.emit_get_element_ptr(spilled, {a_.usize_constant(DYN_VTABLE_FIELD)}, to_table)};
    return operand{
        gir::value{a_.builder_.emit_load(gir::value{table_at, to_table}, to_table), to_table}};
}

auto dyn_objects::erase_owner(const operand& op, types::type& target, const source& src)
    -> result<stdx::option<operand>> {
    auto&      from{a_.type_of(op)};
    const auto of{a_.comp_.nominal_of(from)};
    const auto into{a_.comp_.nominal_of(target)};
    if (!of || !into || !of->creator || !into->creator) { return stdx::option<operand>{}; }
    comp::region_slots slots{a_.comp_};
    const auto         held{slots.type_arguments(*of)};
    const auto         erased{slots.type_arguments(*into)};
    if (held.empty() || erased.empty()) { return stdx::option<operand>{}; }
    const auto& wanted{*erased.front()};
    const auto  callable{wanted.get_data().as_opt<types::function>()};
    const bool  object{wanted.get_kind() == types::type_kind::DYN};
    if (!object && !(callable && callable->erased)) { return stdx::option<operand>{}; }

    // No call made here is the one that the value may be an argument of
    const auto outer{std::exchange(a_.calling_, stdx::none)};
    const auto restore{gsl::finally([&] { a_.calling_ = outer; })};

    // The type wanted says which owners it is made from
    const auto ctor{TRY(a_.comp_.prelude_decl("ErasedFrom", a_.u_, src))};
    const auto generic{ctor.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.ErasedFrom` is a generic function");
    std::vector<call_arg> args;
    args.emplace_back(call_arg{.value = operand{a_.interned_type(from)}});
    const auto made{TRY(a_.call_generic(*generic->fn, std::move(args), src, src))};
    const auto index{a_.comptime_value(made)};
    ASSERT(index && a_.comp_.constants().is_type(*index), "`builtin.ErasedFrom(T)` is a type");
    const auto applied{
        TRY(comp::impls{a_.comp_}.impl_for(target, a_.comp_.constants().type_at(*index)))};

    // An impl leaves such a value out by its bounds, so this is told whether there is one or not
    auto& ctx{a_.comp_.ctx()};
    auto& value{*ctx.pool.value_type(a_.comp_.constants().type_at(held.front()->get_ip_index()))};
    if (TRY(comp::drops{a_.comp_}.must_release(value))) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' has to be released, which a '{}' couldn't tell anyone, so it can't "
                        "own one; keep it in a '{}'",
                        ctx.type_display_name(value),
                        ctx.type_display_name(target),
                        ctx.type_display_name(from)));
    }
    if (!applied) { return stdx::option<operand>{}; }
    if (object) {
        auto& iface{wanted.get_data().as<types::dyn_t>().interface};
        if (!TRY(comp::impls{a_.comp_}.impl_for(value, iface))) {
            return a_.comp_.report(
                a_.u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("'{}' does not implement '{}', so a '{}' can't become a '{}'",
                            ctx.type_display_name(value),
                            ctx.type_display_name(iface),
                            ctx.type_display_name(from),
                            ctx.type_display_name(target)),
                comp::conformance{a_.comp_}.denial_note(value, iface));
        }
    }
    return stdx::option<operand>{TRY(unwrap{a_}.call_impl_method(*applied, "erase", {op}, src))};
}

auto analyzer::prelude_constant(const operand& ctor, types::type& of, const source& src)
    -> result<ip::index> {
    const auto generic{ctor.as_opt<generic_ref>()};
    ASSERT(generic, "what the prelude says of a type is a generic function");
    std::vector<call_arg> args;
    args.emplace_back(call_arg{.value = operand{interned_type(of)}});
    const auto scope{comptime_scope()};
    const auto made{TRY(call_generic(*generic->fn, std::move(args), src, src))};
    const auto index{comptime_value(made)};
    ASSERT(index, "what the prelude says of a type is known at compile time");
    return *index;
}

auto analyzer::value_table_of(types::type& of, const source& src) -> result<ip::index> {
    const auto decl{TRY(comp_.prelude_decl("value_table_of", u_, src))};
    const auto index{TRY(prelude_constant(decl, of, src))};
    // Each table has one hidden global, however often it is asked for
    auto&             type{*comp_.constants().value_at(index).type};
    const std::string symbol{comp_.local_constant_global(index, type)};
    return comp_.constants().intern(ip::address_value{.symbol = symbol, .pointee = {index}},
                                    comp_.ctx().get_pointer(types::mut::CONSTANT, type));
}

auto analyzer::option_of(types::type& held, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto ctor{TRY(comp_.prelude_decl("Option", u_, src))};
    const auto generic{ctor.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.Option` is a generic function");
    std::vector<call_arg> args;
    args.emplace_back(call_arg{.value = operand{interned_type(held)}});
    const auto made{TRY(call_generic(*generic->fn, std::move(args), src, src))};
    const auto index{comptime_value(made)};
    ASSERT(index && comp_.constants().is_type(*index), "`builtin.Option(T)` is a type");
    auto& type{comp_.constants().type_at(*index)};
    TRY(comp_.require_fields(u_, src, type));
    return &type;
}

void dyn_objects::prepare_dyn_call(inst_id call) {
    auto       rec{a_.record(call)};
    const auto object_ref{*rec.ref_field()};
    const auto object_inst{as_inst(object_ref)};
    if (object_inst && !a_.values_.contains(*object_inst)) { return; }
    const auto object{a_.resolve(object_ref, a_.src_of(call))};
    if (!object) { return; }
    const auto dyn{dyn_behind(a_.type_of(*object))};
    if (!dyn || a_.is_comptime()) { return; }
    const auto name{rec.str_field()};
    rec.skip_u32();
    if (rec.ref_field()) { return; }
    const auto written{rec.refs_field().size()};

    // Only a call the vtable can make is prepared, so a bad one still reports at the call
    const auto iface{a_.comp_.nominal_of(dyn->get_data().as<types::dyn_t>().interface)};
    if (!iface) { return; }
    const auto methods{comp::dyn{a_.comp_}.interface_methods(*iface)};
    const auto slot{std::ranges::find(methods, name, &interface_method::name)};
    if (slot == methods.end()) { return; }
    // One that leaves defaults off hands the `dyn` on, which is read here as well
    if (fills_defaults(*iface->owner->uir, slot->func, written + 1) &&
        counted_arguments(*iface->owner->uir, slot->func).most > written) {
        const auto held{a_.resolve_value(object_ref, a_.src_of(call))};
        const auto read{held ? a_.as_runtime(*held, a_.src_of(call)) : stdx::err{held.error()}};
        if (read) { a_.dyn_entries_.insert_or_assign(call, dyn_entry{.data = *read, .entry = {}}); }
        return;
    }
    const auto index{mod::dyn_vtable::HEADER + static_cast<u64>(slot - methods.begin())};
    if (const auto loaded{load_dyn_entry(*object, *dyn, index, a_.src_of(call))}) {
        a_.dyn_entries_.insert_or_assign(call, *loaded);
    }
}

} // namespace ghoti::sema::analysis
