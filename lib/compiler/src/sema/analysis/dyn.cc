#include <algorithm>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace {

// Where a `dyn` value keeps its object's and its vtable's address
constexpr u64 DYN_DATA_FIELD{0};
constexpr u64 DYN_VTABLE_FIELD{1};

// The `dyn I` a pointer or reference points at, if it points at one
[[nodiscard]] auto dyn_behind(const sema::type& t) -> stdx::option<sema::type&> {
    const auto pointee{sema::pointee_of(t)};
    if (!pointee || pointee->get_kind() != sema::type_kind::DYN) { return stdx::none; }
    return *pointee;
}

} // namespace

auto compilation::method_has_defaults(const nominal& iface, std::string_view name) -> bool {
    const auto& m{*iface.owner->uir};
    for (const auto& method : interface_methods(iface)) {
        if (method.name != name || m.tag_of(method.func) != tag::func) { continue; }
        record_reader fn{m, m.data_of(method.func).pl.extra};
        for (const auto param : params_of(m, fn.body_field())) {
            record_reader p{m, m.data_of(param).pl.extra};
            p.skip_str().skip_body();
            if (!p.body_field().empty()) { return true; }
        }
    }

    return false;
}

auto compilation::defaulted_method(const nominal& iface, std::string_view name, usize written)
    -> std::string {
    if (!method_has_defaults(iface, name)) { return std::string{name}; }
    auto       wrapper{ast::default_wrapper_name(name, written)};
    const auto methods{interface_methods(iface)};
    if (std::ranges::contains(methods, wrapper, &interface_method::name)) { return wrapper; }
    return std::string{name};
}

auto compilation::interface_methods(const nominal& iface) -> std::vector<interface_method> {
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
        const bool is_public{(rec.u32_field() & flags::PUBLIC) != 0};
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
            methods.emplace_back<interface_method>({.name      = name,
                                                    .func      = *func,
                                                    .closure   = *yielded,
                                                    .attrs     = attrs,
                                                    .is_public = is_public});
            continue;
        }

        methods.emplace_back<interface_method>(
            {.name = name, .func = *yielded, .attrs = attrs, .is_public = is_public});
    }

    return methods;
}

auto compilation::vtable_for(impl_instance& applied) -> result<std::string_view> {
    if (applied.vtable) { return std::string_view{*applied.vtable}; }
    const auto iface{nominal_of(*applied.interface)};

    // Every method goes in the vtable, so each one's body is analyzed now
    const auto& impl_unit{*applied.entry->owner}; // The coercion asking may be in another module
    const auto& at_impl{impl_unit.uir->src_of(applied.entry->inst)};

    // A parameterized impl's vtable is named for the instance it serves
    mod::dyn_vtable vtable{.symbol = applied.prefix.empty()
                                         ? fmt::format("__vtable.{}", vtables_++)
                                         : fmt::format("__vtable.{}", applied.prefix),
                           .slots  = {}};
    for (const auto& method : interface_methods(*iface)) {
        const auto member{TRY(impl_member(applied, method.name, at_impl))};
        const auto fn{member ? member->as_opt<function_ref>() : stdx::none};
        // A `dyn` may be built before anything checked the impl, so a gap is reported here too
        if (!fn) {
            return report(impl_unit,
                          at_impl,
                          sema::error::MISSING_IMPL_METHOD,
                          fmt::format("`{}` does not implement `{}`: missing method `{}`",
                                      ctx_.type_display_name(*applied.target),
                                      ctx_.type_display_name(*applied.interface),
                                      method.name));
        }

        request_body(*fn->fn);
        vtable.slots.emplace_back(fn->fn->symbol);
    }

    applied.vtable.emplace(vtable.symbol);
    root_source().dyn_vtables.emplace_back(std::move(vtable));
    return std::string_view{*applied.vtable};
}

auto compilation::declares_associated_items(const nominal& iface) -> bool {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(iface.inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();

    // With no associated types to read past, the next list is the associated constants
    if (rec.count() != 0) { return true; }
    return rec.count() != 0;
}

auto compilation::defaults_every_associated_item(const nominal& iface) -> bool {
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

auto compilation::associated_value(const nominal&               iface,
                                   stdx::option<impl_instance&> applied,
                                   std::string_view             name,
                                   const source&                use) -> result<ip::index> {
    const auto& owner{*iface.owner};
    if (applied) {
        if (const auto member{TRY(impl_member(*applied, name, use))}) {
            if (const auto index{member->as_opt<ip::index>()}) { return *index; }
            return report(owner,
                          use,
                          sema::error::TYPE_MISMATCH,
                          fmt::format("'{}' is a method, not an associated constant", name));
        }
    }

    // The interface's default, read in its own module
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
            analyzer    a{*this, owner};
            const auto& at{m.src_of(fallback.back())};
            if (list == 0) { return TRY(a.eval_type(fallback, at))->get_ip_index(); }
            const auto value{TRY(a.eval_comptime(fallback))};
            if (const auto index{value.as_opt<ip::index>()}) { return *index; }
            return report(owner,
                          at,
                          sema::error::COMPTIME_EVALUATION_FAILED,
                          "An associated constant's default must be known at compile time");
        }
    }

    // Reported where the interface is, since `use` may be in another module
    DISCARD(use);
    return report(owner,
                  m.src_of(iface.inst),
                  sema::error::TYPE_MISMATCH,
                  fmt::format("Associated item '{}' has no default, so only an impl gives it a "
                              "value",
                              name));
}

auto compilation::associated_captures(const nominal&               iface,
                                      inst_id                      closure,
                                      stdx::option<impl_instance&> applied,
                                      const source& use) -> result<std::vector<ip::index>> {
    const auto&   m{*iface.owner->uir};
    record_reader rec{m, m.data_of(closure).pl.extra};
    rec.skip_ref();
    std::vector<ip::index> values;
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        rec.skip_ref().skip_u32();
        values.emplace_back(TRY(associated_value(iface, applied, rec.str_field(), use)));
    }

    return values;
}

auto compilation::root_source() -> mod::module_t& {
    for (const auto& u : units()) {
        if (u.source.get() == prog_.root.get()) { return *u.source; }
    }

    return *units_.front()->source;
}

auto analyzer::analyze_dyn_type(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    auto&       iface{*TRY(resolve_type(*rec.ref_field(), src))};

    // `dyn I(Assoc = T)` binds associated types by name, a later binding of one replacing it
    std::vector<std::pair<std::string_view, gsl::not_null<sema::type*>>> bound;
    const auto                                                           count{rec.count()};
    for (u32 i{0}; i < count; ++i) {
        const auto name{rec.str_field()};
        const auto type_ref{*rec.ref_field()};
        const auto at{
            as_inst(type_ref).transform([&](inst_id t) { return src_of(t); }).value_or(src)};
        bound.emplace_back(name, TRY(resolve_type(type_ref, at)));
    }

    auto& ctx{comp_.ctx()};
    if (iface.get_kind() != sema::type_kind::INTERFACE) {
        if (iface.is_poison()) { return stdx::err{stop::POISON}; }
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("`dyn` requires an interface; found `{}`", ctx.type_display_name(iface)));
    }

    const auto n{comp_.nominal_of(iface)};
    ASSERT(n, "Sema declares every nominal type it reaches");
    const auto& names{iface.get_data().as<sema::types::interface_t>().assoc_type_names};
    const auto  iface_name{ctx.type_display_name(iface)};
    for (const auto& [name, type] : bound) {
        if (!std::ranges::contains(names, name)) {
            return comp_.report(u_,
                                src,
                                sema::error::DYN_UNBOUND_ASSOC,
                                fmt::format("`{}` has no associated type `{}`", iface_name, name));
        }
    }

    // A call through a `dyn` passes only a pointer, so no method may take `self` by value
    const auto& im{*n->owner->uir};
    for (const auto& method : comp_.interface_methods(*n)) {
        const auto shape{shape_of_signature(im, method.func)};
        if (shape.has_self && shape.how == ast::type_modifier::modifier::VALUE) {
            return comp_.report(u_,
                                src,
                                sema::error::DYN_BY_VALUE_SELF,
                                fmt::format("`{}` is not `dyn`-safe: method `{}` passes `self`, "
                                            "`@This()`, or an unbound associated type by value",
                                            iface_name,
                                            method.name));
        }
    }

    // Each associated type is bound as written, else to its default
    const auto written{[&](std::string_view name) -> stdx::option<sema::type&> {
        for (const auto& [bound_name, type] : std::views::reverse(bound)) {
            if (bound_name == name) { return *type; }
        }

        return stdx::none;
    }};
    const bool every_bound{
        std::ranges::all_of(names, [&](auto name) { return written(name).has_value(); })};
    if (!every_bound && comp_.declares_associated_items(*n) &&
        !comp_.defaults_every_associated_item(*n)) {
        for (const auto& item : associated_items(im, n->inst, true)) {
            if (item.defaulted || written(item.name)) { continue; }
            return comp_.report(u_,
                                src,
                                sema::error::DYN_UNBOUND_ASSOC,
                                fmt::format("`&dyn {}` needs associated type `{}` bound: write "
                                            "`dyn {}({} = ...)`",
                                            iface_name,
                                            item.name,
                                            iface_name,
                                            item.name));
        }
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("`&dyn {}` needs a default for each associated "
                                        "constant, which a `dyn` can't take from an impl",
                                        iface_name));
    }

    auto bindings{ctx.pool.get_many_unsafe(names.size())};
    for (usize i{0}; i < names.size(); ++i) {
        if (const auto type{written(names[i])}) {
            bindings[i] = &*type;
            continue;
        }

        const auto value{TRY(comp_.associated_value(*n, stdx::none, names[i], src))};
        bindings[i] = &comp_.constants().type_at(value);
    }

    return interned_type(ctx.get_dyn(iface, bindings));
}

auto analyzer::comptime_dyn_object(const operand& op) -> stdx::option<ip::index> {
    const auto known{comptime_value(op)};
    if (!known || comp_.constants().is_type(*known)) { return stdx::none; }
    const auto dyn{known_as<ip::dyn_value>(comp_.constants(), *known)};
    return dyn ? dyn->object : stdx::none;
}

auto analyzer::runtime_dyn(const ip::dyn_value& dyn, sema::type& type, const source& src)
    -> result<gir::value> {
    if (dyn.object) {
        const auto built{TRY(coerce_to_dyn(operand{*dyn.object}, type, src))};
        return as_runtime(*built, src);
    }

    // A global's `dyn` reads the global where it lives
    auto&      ctx{comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(sema::types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(sema::type_kind::OPAQUE))};
    const auto data{builder_.emit_global_addr(dyn.data_symbol, opaque_ptr, true)};
    return fat_dyn(gir::value{data, opaque_ptr}, dyn.vtable_symbol, type);
}

auto analyzer::coerce_to_dyn(const operand& op, sema::type& target, const source& src)
    -> result<stdx::option<operand>> {
    const auto dyn{dyn_behind(target)};
    if (!dyn) { return stdx::option<operand>{}; }
    auto& from{type_of(op)};
    // A builtin type an impl gives the interface becomes a `dyn` like a nominal one
    const auto concrete{sema::pointee_of(from)};
    if (!concrete || concrete->get_kind() == sema::type_kind::DYN) {
        return stdx::option<operand>{};
    }
    // A read-only pointer never becomes one that writes, so `&T` doesn't give a `&mut dyn`
    if (!target.is_constant() && !target.is_poly() && (from.is_constant() || from.is_poly())) {
        return stdx::option<operand>{};
    }

    auto&      iface{dyn->get_data().as<sema::types::dyn_t>().interface};
    const auto impls{TRY(comp_.impls_of(*concrete))};
    const auto applied{
        std::ranges::find_if(impls, [&](const auto impl) { return impl->interface == iface; })};
    // A pointer's type alone admits any aggregate, so the missing impl is reported here
    if (applied == impls.end()) {
        auto& ctx{comp_.ctx()};
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' does not implement '{}', so it can't become a '{}'",
                                        ctx.type_display_name(*concrete),
                                        ctx.type_display_name(iface),
                                        ctx.type_display_name(target)));
    }

    // Each associated type the `dyn` pins must be the one the impl binds
    const auto& bound{dyn->get_data().as<sema::types::dyn_t>().assoc_bindings};
    const auto& names{iface.get_data().as<sema::types::interface_t>().assoc_type_names};
    if (!bound.empty()) {
        const auto iface_nominal{comp_.nominal_of(iface)};
        ASSERT(iface_nominal, "Sema declares every nominal type it reaches");
        for (usize i{0}; i < bound.size() && i < names.size(); ++i) {
            const auto given{TRY(comp_.associated_value(*iface_nominal, **applied, names[i], src))};
            if (given == bound[i]->get_ip_index()) { continue; }
            auto& ctx{comp_.ctx()};
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("'{}' binds '{}' to '{}', so it isn't a '{}'",
                                            ctx.type_display_name(*concrete),
                                            names[i],
                                            ctx.type_display_name(comp_.constants().type_at(given)),
                                            ctx.type_display_name(*dyn)));
        }
    }

    // A global's address and its vtable are both symbols, so the pair is a constant
    if (is_comptime()) {
        const auto known{comptime_value(op)};
        const auto address{known ? known_as<ip::address_value>(comp_.constants(), *known)
                                 : stdx::none};
        const bool memory{known && known_is<ip::memory_value>(comp_.constants(), *known)};
        if (!memory && !address) { return comp_.needs_runtime(u_, src); }

        // A value with no symbol of its own is kept whole, its calls dispatched to the impl
        const auto  vtable{TRY(comp_.vtable_for(**applied))};
        const bool  symbolic{address && !address->symbol.empty()};
        std::string data_symbol{symbolic ? address->symbol : std::string{}};
        return stdx::option<operand>{comp_.constants().intern(
            ip::dyn_value{.data_symbol   = std::move(data_symbol),
                          .vtable_symbol = std::string{vtable},
                          .object        = symbolic ? stdx::none : stdx::option<ip::index>{*known}},
            target)};
    }

    const auto vtable{TRY(comp_.vtable_for(**applied))};
    TRY(require_runtime(src));
    return stdx::option<operand>{operand{fat_dyn(TRY(as_runtime(op, src)), vtable, target)}};
}

auto analyzer::fat_dyn(const gir::value& data, std::string_view vtable, sema::type& target)
    -> gir::value {
    // `{ data, vtable }` is built in a slot typed by the bare `dyn`, then read out
    auto&      dyn{*dyn_behind(target)};
    auto&      ctx{comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(sema::types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(sema::type_kind::OPAQUE))};
    const auto table{builder_.emit_global_addr(std::string{vtable}, opaque_ptr, true)};
    const auto slot{builder_.emit_alloca(dyn)};
    const auto data_at{builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    builder_.emit_store(gir::value{data_at, opaque_ptr}, gir::value{data.data, opaque_ptr})
        .is_initializer = true;
    const auto table_at{builder_.emit_get_element_ptr(
        gir::value{slot, dyn}, {usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    builder_.emit_store(gir::value{table_at, opaque_ptr}, gir::value{table, opaque_ptr})
        .is_initializer = true;
    return gir::value{builder_.emit_load(gir::value{slot, dyn}, target), target};
}

auto analyzer::call_dyn(inst_id              call,
                        const operand&       object,
                        std::string_view     name,
                        gsl::span<const ref> args,
                        const source&        src) -> result<stdx::option<operand>> {
    auto&      fat_type{type_of(object)};
    const auto dyn{dyn_behind(fat_type)};
    if (!dyn) { return stdx::option<operand>{}; }

    auto&      iface_type{dyn->get_data().as<sema::types::dyn_t>().interface};
    const auto iface{comp_.nominal_of(iface_type)};
    ASSERT(iface, "Sema declares every nominal type it reaches");

    // A call leaving defaulted arguments off goes through the wrapper's slot
    const auto methods{comp_.interface_methods(*iface)};
    const auto chosen{comp_.defaulted_method(*iface, name, args.size())};
    const auto slot{std::ranges::find(methods, chosen, &interface_method::name)};
    if (slot == methods.end()) {
        return comp_.report(u_,
                            src,
                            sema::error::UNDECLARED_IDENTIFIER,
                            fmt::format("Type '{}' has no field named '{}'",
                                        comp_.ctx().type_display_name(fat_type),
                                        name));
    }

    // A sealed method is only called from its interface's module
    if (!slot->is_public && iface->owner->source.get() != u_.source.get()) {
        return comp_.report(
            u_,
            src,
            sema::error::SEALED_METHOD,
            fmt::format("`{}` is a sealed interface method and is not callable here", name));
    }

    // A `dyn` built at compile time keeps its object, so the call goes straight to the impl
    if (const auto held{comptime_dyn_object(object)}) {
        auto&      pool{comp_.constants()};
        auto&      concrete{*sema::pointee_of(*pool.value_at(*held).type)};
        const auto impls{TRY(comp_.impls_of(concrete))};
        const auto applied{std::ranges::find_if(
            impls, [&](const auto impl) { return impl->interface == iface_type; })};
        ASSERT(applied != impls.end(), "a compile-time `dyn` was built from its impl");
        std::vector<operand> values;
        values.emplace_back(*held);
        for (const auto arg : args) { values.emplace_back(TRY(resolve_value(arg, src))); }
        return stdx::option<operand>{
            TRY(call_impl_method(**applied, name, std::move(values), src))};
    }

    // The method's parameter and return types come from the interface's own signature
    const auto& owner{*iface->owner};
    const auto& m{*owner.uir};
    const auto  named{std::ranges::find(methods, name, &interface_method::name)};
    if (named != methods.end() && lists_discardable(m, named->attrs)) {
        discardable_calls_.insert(call);
    }

    record_reader rec{m, m.data_of(slot->func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};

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
        return comp_.report(
            u_,
            src,
            sema::error::ASSIGNMENT_TO_CONST,
            fmt::format("`{}` takes `{}`, which a read-only '{}' can't give",
                        name,
                        *self_how == self_modifier::MUT_REF ? "&mut self" : "^mut self",
                        comp_.ctx().type_display_name(fat_type)));
    }

    // A `mut?` method takes its mutability from the receiver's type, which `dyn` erases
    const bool poly_self{
        self_how && (*self_how == self_modifier::POLY_REF || *self_how == self_modifier::POLY_PTR)};
    if (poly_self) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_POLY_MUTABILITY,
                            fmt::format("`{}` takes a `mut?` parameter, so it can't be called "
                                        "through `dyn {}`",
                                        name,
                                        comp_.ctx().type_display_name(iface_type)));
    }

    analyzer sig{comp_, owner};
    // An associated type the `dyn` binds is that binding, any other its default
    if (slot != methods.end() && slot->closure) {
        const auto&   bound{dyn->get_data().as<sema::types::dyn_t>().assoc_bindings};
        const auto&   names{iface_type.get_data().as<sema::types::interface_t>().assoc_type_names};
        record_reader closure_rec{m, m.data_of(*slot->closure).pl.extra};
        std::vector<ip::index> captures;
        closure_rec.skip_ref();
        for (u32 i{0}, count{closure_rec.count()}; i < count; ++i) {
            closure_rec.skip_ref().skip_u32();
            const auto item{closure_rec.str_field()};
            const auto at{std::ranges::find(names, item)};
            if (at != names.end() && static_cast<usize>(at - names.begin()) < bound.size()) {
                captures.emplace_back(
                    bound[static_cast<usize>(at - names.begin())]->get_ip_index());
                continue;
            }

            captures.emplace_back(TRY(comp_.associated_value(*iface, stdx::none, item, src)));
        }

        sig.enter(member_context{.captures = std::move(captures)});
    }

    if (params.size() != args.size() + 1) {
        return comp_.report(
            u_,
            src,
            sema::error::ARITY_MISMATCH,
            fmt::format("Expected {} arguments, found {}", params.size() - 1, args.size()));
    }

    TRY(require_runtime(src));
    const auto index{static_cast<u64>(slot - methods.begin())};
    const auto loaded{[&] -> result<dyn_entry> {
        if (const auto found{dyn_entries_.find(call)}; found != dyn_entries_.end()) {
            return found->second;
        }

        return load_dyn_entry(object, *dyn, index, src);
    }()};
    if (!loaded) { return stdx::err{loaded.error()}; }
    std::vector<gir::value>  values;
    std::vector<sema::type*> param_types{&loaded->data.type.value()};
    values.emplace_back(loaded->data);
    // A later type may ask a parameter's type but never its value, `self`'s included
    sig.bind(params[0], operand{gir::value{gir::local_id{}, *loaded->data.type}});
    for (usize i{0}; i < args.size(); ++i) {
        record_reader p{m, m.data_of(params[i + 1]).pl.extra};
        p.skip_str();
        auto& param_type{*TRY(sig.signature_type(p.body_field(), m.src_of(params[i + 1])))};
        sig.bind(params[i + 1], operand{gir::value{gir::local_id{}, param_type}});
        param_types.emplace_back(&param_type);
        const auto arg{TRY(resolve_value(args[i], src))};
        const auto coerced{TRY(coerce_to(
            arg,
            param_type,
            src,
            {.what = use_site::kind::ARGUMENT, .arg_index = i + 1, .callee = slot->name}))};
        values.emplace_back(TRY(as_runtime(coerced, src)));
    }

    auto& ret_type{*TRY(sig.signature_type(ret, m.src_of(slot->func)))};

    // The entry is called as the method's own signature, taking the data pointer as `self`
    auto& ctx{comp_.ctx()};
    auto  span{ctx.pool.get_many_unsafe(param_types.size())};
    std::ranges::copy(param_types, span.begin());
    auto&      fn_type{ctx.get_function(span, ret_type, false, ast::calling_convention::C, false)};
    const auto result{builder_.emit_indirect_call(
        gir::value{loaded->entry.data, fn_type}, std::move(values), ret_type)};
    if (!result) { return stdx::option<operand>{void_value()}; }
    return stdx::option<operand>{operand{gir::value{*result, ret_type}}};
}

auto analyzer::load_dyn_entry(const operand& object, sema::type& dyn, u64 index, const source& src)
    -> result<dyn_entry> {
    auto&      ctx{comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(sema::types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(sema::type_kind::OPAQUE))};
    const auto spilled{TRY(spill_dyn(object, dyn, src))};
    const auto data_at{
        builder_.emit_get_element_ptr(spilled, {usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    const auto table_at{
        builder_.emit_get_element_ptr(spilled, {usize_constant(DYN_VTABLE_FIELD)}, opaque_ptr)};
    const auto data{builder_.emit_load(gir::value{data_at, opaque_ptr}, opaque_ptr)};
    const auto table{builder_.emit_load(gir::value{table_at, opaque_ptr}, opaque_ptr)};
    // The table is an array of code pointers
    auto&      table_ptr{ctx.get_pointer(sema::types::mut::CONSTANT, opaque_ptr)};
    const auto entry_at{builder_.emit_get_element_ptr(
        gir::value{table, table_ptr}, {usize_constant(index)}, opaque_ptr)};
    const auto entry{builder_.emit_load(gir::value{entry_at, opaque_ptr}, opaque_ptr)};
    return dyn_entry{.data = gir::value{data, opaque_ptr}, .entry = gir::value{entry, opaque_ptr}};
}

auto analyzer::spill_dyn(const operand& object, sema::type& dyn, const source& src)
    -> result<gir::value> {
    // A field holding the `dyn` is read from where it lives
    const auto fat{TRY([&] -> result<gir::value> {
        if (const auto p{object.as_opt<place>()}) { return read(*p, src); }
        return as_runtime(object, src);
    }())};
    const auto spilled{builder_.emit_alloca(dyn)};
    builder_.emit_store(gir::value{spilled, dyn}, fat);
    return gir::value{spilled, dyn};
}

auto analyzer::builtin_dyn_cast(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 2, src));
    const auto target_at{arg_src(src, 0).value_or(src)};
    auto&      target{*TRY(resolve_type(args[0], target_at))};
    if (target.get_kind() != sema::type_kind::POINTER &&
        target.get_kind() != sema::type_kind::REFERENCE) {
        return comp_.report(u_,
                            target_at,
                            sema::error::TYPE_MISMATCH,
                            "`@dynCast` target must be a pointer or reference type (`^T` / `&T`)");
    }

    const auto object_at{arg_src(src, 1).value_or(src)};
    const auto object{TRY(resolve(args[1], object_at))};
    auto&      from{type_of(object)};
    const auto dyn{dyn_behind(from)};
    if (!dyn) {
        return comp_.report(
            u_,
            object_at,
            sema::error::TYPE_MISMATCH,
            fmt::format("`@dynCast` source must be a `&dyn I` / `^dyn I`; found `{}`",
                        comp_.ctx().type_display_name(from)));
    }

    TRY(require_runtime(src));
    auto&      ctx{comp_.ctx()};
    auto&      opaque_ptr{ctx.get_pointer(sema::types::mut::CONSTANT,
                                          ctx.get_builtin_resolved_type(sema::type_kind::OPAQUE))};
    const auto spilled{TRY(spill_dyn(object, *dyn, src))};
    const auto data_at{
        builder_.emit_get_element_ptr(spilled, {usize_constant(DYN_DATA_FIELD)}, opaque_ptr)};
    return gir::value{builder_.emit_load(gir::value{data_at, opaque_ptr}, target), target};
}

void analyzer::prepare_dyn_call(inst_id call) {
    auto       rec{record(call)};
    const auto object_ref{*rec.ref_field()};
    const auto object_inst{as_inst(object_ref)};
    if (object_inst && !values_.contains(*object_inst)) { return; }
    const auto object{resolve(object_ref, src_of(call))};
    if (!object) { return; }
    const auto dyn{dyn_behind(type_of(*object))};
    if (!dyn || is_comptime()) { return; }
    const auto name{rec.str_field()};
    rec.skip_u32();
    if (rec.ref_field()) { return; }
    const auto written{rec.refs_field().size()};

    // Only a call the vtable can make is prepared, so a bad one still reports at the call
    const auto iface{comp_.nominal_of(dyn->get_data().as<sema::types::dyn_t>().interface)};
    if (!iface) { return; }
    const auto methods{comp_.interface_methods(*iface)};
    const auto chosen{comp_.defaulted_method(*iface, name, written)};
    const auto slot{std::ranges::find(methods, chosen, &interface_method::name)};
    if (slot == methods.end()) { return; }
    const auto index{static_cast<u64>(slot - methods.begin())};
    if (const auto loaded{load_dyn_entry(*object, *dyn, index, src_of(call))}) {
        dyn_entries_.insert_or_assign(call, *loaded);
    }
}

} // namespace ghoti::sema::analysis
