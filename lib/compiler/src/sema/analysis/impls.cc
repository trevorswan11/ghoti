#include <algorithm>
#include <array>
#include <bit>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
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
#include "compiler/syntax/builtins.hh"
#include "stdx/assert.hh"
#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::sema::analysis {

namespace {

// An impl's parameter list, target body and interface body
struct impl_shape {
    gsl::span<const inst_id> params;
    gsl::span<const inst_id> interface;
    gsl::span<const inst_id> target;
};

[[nodiscard]] auto shape_of(const module_t& m, inst_id impl) -> impl_shape {
    record_reader rec{m, m.data_of(impl).pl.extra};
    const auto    params{rec.body_field()};
    const auto    interface{rec.body_field()};
    const auto    target{rec.body_field()};
    return impl_shape{.params = params, .interface = interface, .target = target};
}

// The instruction a body yields, if it ends in a `yield` of one
[[nodiscard]] auto yielded_inst(const module_t& m, gsl::span<const inst_id> body)
    -> stdx::option<inst_id> {
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    return as_inst(m.data_of(body.back()).un.operand);
}

constexpr std::string_view REFERENCE_TARGET{
    "An impl can't target a reference: references are transparent, so the impl for `T` already "
    "covers `&T`"};

// The `builtin_t` a `builtin` instruction calls
[[nodiscard]] auto builtin_called(const module_t& m, inst_id inst) -> syntax::builtin_t {
    record_reader rec{m, m.data_of(inst).pl.extra};
    return static_cast<syntax::builtin_t>(rec.u32_field());
}

// Whether a parameterized impl's target has a shape its parameters can be matched through
[[nodiscard]] auto is_impl_shape(const module_t& m, inst_id inst) -> bool {
    switch (m.tag_of(inst)) {
    case tag::call:
    case tag::field_call:
    case tag::ptr_type:
    case tag::ptr_type_aligned:
    case tag::ref_type:
    case tag::slice_type:
    case tag::slice_type_aligned:
    case tag::array_type:         return true;
    case tag::builtin:            return builtin_called(m, inst) == syntax::builtin_t::INT;
    default:                      return false;
    }
}

// The parameter a blanket impl, as `impl(T: type) I for T`, targets outright
[[nodiscard]] auto blanket_param(const module_t& m, inst_id impl) -> stdx::option<inst_id> {
    const auto shape{shape_of(m, impl)};
    const auto pattern{yielded_inst(m, shape.target)};
    if (!pattern || !std::ranges::contains(shape.params, *pattern)) { return stdx::none; }
    return pattern;
}

[[nodiscard]] auto is_blanket(const impl_entry& entry) -> bool {
    return blanket_param(*entry.owner->uir, entry.inst).has_value();
}

// Whether an impl written for `built` applies to `target`
[[nodiscard]] auto covers(const sema::type& built, const sema::type& target) -> bool {
    if (&built == &target || sema::is_same_unqualified(built, target)) { return true; }
    if (built.get_kind() != target.get_kind()) { return false; }
    if (!built.is_constant() && target.is_constant()) { return false; }
    if (built.is_volatile() != target.is_volatile()) { return false; }
    const auto& b{built.get_data()};
    const auto& t{target.get_data()};
    if (const auto bs{b.as_opt<sema::types::slice>()}) {
        const auto& ts{t.as<sema::types::slice>()};
        return (!bs->null_terminated || ts.null_terminated) &&
               covers(bs->underlying, ts.underlying);
    }
    if (const auto ba{b.as_opt<sema::types::array>()}) {
        const auto& ta{t.as<sema::types::array>()};
        return ba->len == ta.len && (!ba->null_terminated || ta.null_terminated) &&
               covers(ba->underlying, ta.underlying);
    }
    if (const auto bp{b.as_opt<sema::types::pointer>()}) {
        return covers(bp->underlying, t.as<sema::types::pointer>().underlying);
    }
    if (const auto br{b.as_opt<sema::types::reference>()}) {
        return covers(br->underlying, t.as<sema::types::reference>().underlying);
    }
    return false;
}

} // namespace

auto impl_key_hash::operator()(const impl_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.entry.get()))};
    h.combine(static_cast<u64>(std::bit_cast<uptr>(key.target.get())));
    return h.finalize();
}

auto compilation::register_impl(const unit& u, decl_id decl) -> void {
    const auto& d{u.uir->decl_at(decl)};
    const auto  impl{yielded_inst(*u.uir, u.uir->body(d.value_body))};
    if (!impl || u.uir->tag_of(*impl) != tag::impl_decl) { return; }
    impls_.emplace_back(arena_.make<impl_entry>(impl_entry{
        .owner = units_[u.index],
        .decl  = decl,
        .inst  = *impl,
    }));
}

auto compilation::analyze_impl_roots(const unit& u, decl_id decl) -> void {
    const auto entry{std::ranges::find_if(impls_, [&](const auto& e) {
        return e->owner.get() == units_[u.index].get() && e->decl == decl;
    })};
    if (entry == impls_.end()) { return; }

    // A parameterized impl's members are analyzed only for the targets that use them
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, (*entry)->inst)};
    if (!shape.params.empty()) {
        note_bounded_impl(**entry);
        // An inherent impl of an imported module's ctor belongs to that module
        const auto call{yielded_inst(m, shape.target)};
        if (shape.interface.empty() && call && m.tag_of(*call) == tag::field_call) {
            record_reader rec{m, m.data_of(*call).pl.extra};
            const auto    callee{as_inst(*rec.ref_field())};
            analyzer      a{*this, u};
            const auto    object{callee && m.tag_of(*callee) == tag::decl_val
                                     ? a.analyze_decl(decl_id{m.data_of(*callee).un.aux})
                                     : result<operand>{stdx::err{stop::POISON}}};
            if (object && object->is<module_ref>()) {
                DISCARD(report(u,
                               m.src_of((*entry)->inst),
                               sema::error::ORPHAN_IMPL,
                               "an inherent `impl T` requires `T` to be declared in this module"));
            }
        }
        return;
    }

    const auto applied{plain_impl(**entry)};
    if (!applied || !*applied) { return; }
    auto&      impl{**applied};
    const auto ns{m.namespace_of(impl.entry->inst)};
    if (!ns) { return; }
    for (const auto member : ns->decls) {
        const auto& d{m.decl_at(member)};
        if (d.kind != decl_kind::VALUE || is_deferred_error(u, d)) { continue; }
        DISCARD(analyze_impl_decl(impl, member, *d.node));
    }

    // The interface's defaults the impl doesn't write are its members too
    const auto iface{impl.interface ? nominal_of(*impl.interface) : stdx::none};
    if (!iface) { return; }
    for (const auto& method : interface_methods(*iface)) {
        const bool written{std::ranges::any_of(ns->decls, [&](decl_id member) {
            return m.string(m.decl_at(member).name) == method.name;
        })};
        if (written) { continue; }
        DISCARD(default_method(impl, method.name));
    }
}

auto compilation::check_bounded_impl(const impl_entry& entry) -> void {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (shape.params.empty() || impl_where(m, entry.inst).empty()) { return; }
    run_bounded_check([&] { DISCARD(bounded_impl_methods(entry)); });
}

auto compilation::bounded_impl_methods(const impl_entry& entry) -> result<void> {
    const auto& u{*entry.owner};
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, entry.inst)};
    const auto& src{m.src_of(entry.inst)};

    // Each type parameter gets a stand-in, each value parameter an unknown value
    analyzer                                a{*this, u};
    std::vector<gsl::not_null<sema::type*>> stand_ins;
    for (const auto param : params_of(m, shape.params)) {
        record_reader p{m, m.data_of(param).pl.extra};
        const auto    name{p.str_field()};
        const auto    type_body{p.body_field()};
        const auto    written{written_type(m, type_body)};
        if (written == well_known::type_type) {
            auto& stand_in{make_stand_in(u, name, "impl")};
            a.bind(param, operand{stand_in.get_ip_index()});
            stand_ins.emplace_back(&stand_in);
            continue;
        }
        if (type_body.empty() || written == well_known::auto_type) { return {}; }
        auto& declared{*TRY(a.signature_type(type_body, m.src_of(param)))};
        a.bind(param, operand{constants().intern(ip::undefined_value{}, declared)});
    }
    if (stand_ins.empty()) { return {}; }

    // The bounds the impl's clause gives them, and facts about types built from them
    for (const auto& item : impl_where(m, entry.inst)) {
        if (item.subject.empty()) { continue; }
        const auto& at{m.src_of(item.bound.back())};
        auto&       subject{*TRY(a.eval_type(item.subject, at))};
        auto&       iface{*TRY(a.eval_type(item.bound, at))};
        if (iface.get_kind() != sema::type_kind::INTERFACE) { return {}; }
        if (const auto info{stand_in_of(subject)}) {
            bound_stand_in(*info, iface);
            info->written.emplace_back(&iface);
            if (!info->bound_at) { info->bound_at.emplace(at); }
            continue;
        }
        if (stand_in_within(subject)) { add_stand_in_fact(subject, iface); }
    }
    bool any_bounded{false};
    for (const auto stand_in : stand_ins) {
        auto& info{*stand_in_of(*stand_in)};
        info.dependent = info.bounds.empty();
        any_bounded    = any_bounded || !info.dependent;
    }
    if (!any_bounded) { return {}; }

    // The impl applies to its target built over the stand-ins, as it would to any instance
    auto&      target{*TRY(a.eval_type(shape.target, src))};
    const auto iface{shape.interface.empty()
                         ? stdx::option<sema::type&>{}
                         : stdx::option<sema::type&>{*TRY(a.eval_type(shape.interface, src))}};
    const auto generic{lasting_name(iface
                                        ? fmt::format("impl {} for {}",
                                                      ctx_.type_display_name(*iface),
                                                      ctx_.type_display_name(target))
                                        : fmt::format("impl {}", ctx_.type_display_name(target)))};
    for (const auto stand_in : stand_ins) { stand_in_of(*stand_in)->generic = generic; }
    const auto applied{[&] -> result<stdx::option<impl_instance&>> {
        for (const auto impl : TRY(impls_of(target))) {
            if (impl->entry.get() == &entry) { return stdx::option<impl_instance&>{*impl}; }
        }
        return stdx::option<impl_instance&>{};
    }()};
    if (!applied || !*applied) { return {}; }

    // Each method the impl writes is analyzed into a function nothing keeps
    const auto ns{m.namespace_of(entry.inst)};
    if (!ns) { return {}; }
    for (const auto member : ns->decls) {
        const auto& d{m.decl_at(member)};
        if (d.kind != decl_kind::VALUE || !d.node) { continue; }
        const auto value{analyze_impl_decl(**applied, member, *d.node)};
        if (const auto fn{value ? value->as_opt<function_ref>() : stdx::none}) {
            analyze_scratch(*fn->fn);
        }
    }
    return {};
}

auto compilation::plain_impl(const impl_entry& entry) -> result<stdx::option<impl_instance&>> {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (!shape.params.empty()) { return stdx::option<impl_instance&>{}; }
    analyzer   a{*this, *entry.owner};
    const auto target{TRY(a.eval_type(shape.target, m.src_of(entry.inst)))};
    for (const auto impl : TRY(impls_of(*target))) {
        if (impl->entry.get() == &entry) { return stdx::option<impl_instance&>{*impl}; }
    }
    return stdx::option<impl_instance&>{};
}

auto compilation::resolving_target(const impl_entry& entry) const -> bool {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (!shape.params.empty()) { return false; }
    const auto named{yielded_inst(m, shape.target)};
    if (!named || m.tag_of(*named) != tag::decl_val) { return false; }
    return is_resolving(*entry.owner, decl_id{m.data_of(*named).un.aux});
}

auto compilation::impl_params_for(const impl_entry& entry, sema::type& target)
    -> result<stdx::option<std::vector<ip::index>>> {
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    const auto& src{m.src_of(entry.inst)};

    // A plain impl names its target outright
    if (shape.params.empty()) {
        // A target that failed to evaluate reported its error where the impl is written
        if (broken_impls_.contains(&entry)) { return stdx::option<std::vector<ip::index>>{}; }
        analyzer   a{*this, *entry.owner};
        const auto named{a.eval_type(shape.target, src)};
        if (!named && named.error() == stop::POISON) {
            broken_impls_.insert(&entry);
            return stdx::option<std::vector<ip::index>>{};
        }
        if (TRY(named)->get_kind() == sema::type_kind::REFERENCE) {
            broken_impls_.insert(&entry);
            return report(
                *entry.owner, src, sema::error::TYPE_MISMATCH, std::string{REFERENCE_TARGET});
        }
        if (named->get() != &target) { return stdx::option<std::vector<ip::index>>{}; }
        return stdx::option<std::vector<ip::index>>{std::vector<ip::index>{}};
    }

    // A parameterized impl matches the instances of the ctor it calls with its parameters
    if (broken_impls_.contains(&entry)) { return stdx::option<std::vector<ip::index>>{}; }
    const auto pattern{yielded_inst(m, shape.target)};
    const auto broken{
        [&](std::string_view message) -> result<stdx::option<std::vector<ip::index>>> {
            broken_impls_.insert(&entry);
            return report(*entry.owner, src, sema::error::TYPE_MISMATCH, std::string{message});
        }};
    if (pattern && m.tag_of(*pattern) == tag::ref_type) { return broken(REFERENCE_TARGET); }

    // A blanket impl applies to every type, as far as its `where` clause lets it
    if (const auto param{blanket_param(m, entry.inst)}) {
        record_reader p{m, m.data_of(*param).pl.extra};
        p.skip_str();
        if (written_type(m, p.body_field()) != well_known::type_type || shape.params.size() != 1) {
            return broken("A blanket impl has one parameter, the `type` it targets, as in "
                          "`impl(T: type) I for T`");
        }
        if (shape.interface.empty()) {
            return broken("A blanket impl implements an interface; `impl(T: type) T` would give "
                          "every type its members");
        }
        return stdx::option<std::vector<ip::index>>{std::vector{target.get_ip_index()}};
    }
    if (!pattern || !is_impl_shape(m, *pattern)) {
        return broken("A parameterized impl's target calls a type constructor with its "
                      "parameters, as in `impl(T: type) I for Box(T)`, or spells a slice, array, "
                      "pointer, reference or `@Int` over them");
    }
    const bool calls{m.tag_of(*pattern) == tag::call || m.tag_of(*pattern) == tag::field_call};
    if (calls && !TRY(called_ctor(entry, *pattern))) {
        return broken("A parameterized impl's target calls a type constructor declared by name");
    }

    impl_unification unified{.bound = std::vector<stdx::option<ip::index>>(shape.params.size())};
    if (!TRY(unify_impl_shape(entry, shape.params, *pattern, target, unified))) {
        return stdx::option<std::vector<ip::index>>{};
    }

    std::vector<ip::index> values;
    for (const auto value : unified.bound) {
        if (!value) {
            return report(*entry.owner,
                          src,
                          sema::error::TYPE_MISMATCH,
                          "Each impl parameter must be an argument of a type constructor the "
                          "target calls, as in `Pair(Box(T), i32)`");
        }
        values.emplace_back(*value);
    }

    // Fixed arguments match when the target, built from the bound parameters, covers this type
    if (unified.fixed) {
        analyzer a{*this, *entry.owner};
        for (usize k{0}; k < shape.params.size(); ++k) { a.bind(shape.params[k], values[k]); }
        const auto built{TRY(a.eval_type(shape.target, src))};
        if (!covers(*built, target)) { return stdx::option<std::vector<ip::index>>{}; }
    }

    return stdx::option<std::vector<ip::index>>{std::move(values)};
}

auto compilation::called_ctor(const impl_entry& entry, inst_id call)
    -> result<stdx::option<ctor_call>> {
    // The ctor is a declaration of this module, or a member of an imported one as `std.Option`
    const auto&           m{*entry.owner->uir};
    const auto&           src{m.src_of(call)};
    record_reader         rec{m, m.data_of(call).pl.extra};
    const auto            callee{as_inst(*rec.ref_field())};
    stdx::option<decl_id> ctor_decl;
    const unit*           ctor_unit{entry.owner.get()};
    if (m.tag_of(call) == tag::call) {
        rec.skip_ref();
        if (callee && m.tag_of(*callee) == tag::decl_val) {
            const decl_id decl{m.data_of(*callee).un.aux};
            ctor_decl.emplace(decl);

            // A declaration may alias a ctor declared elsewhere, as `const Result = std.Result`
            const auto& d{m.decl_at(decl)};
            const auto  init{d.value_body ? yielded_inst(m, m.body(d.value_body)) : stdx::none};
            if (init && (m.tag_of(*init) == tag::field_val || m.tag_of(*init) == tag::decl_val)) {
                analyzer   a{*this, *entry.owner};
                const auto named{TRY(a.analyze_decl(decl))};
                if (const auto g{named.as_opt<generic_ref>()}) {
                    ctor_decl.emplace(g->fn->decl);
                    ctor_unit = g->fn->owner.get();
                }
            }
        }
    } else {
        const auto name{rec.str_field()};
        rec.skip_u32().skip_ref();
        if (callee && m.tag_of(*callee) == tag::decl_val) {
            analyzer   a{*this, *entry.owner};
            const auto object{TRY(a.analyze_decl(decl_id{m.data_of(*callee).un.aux}))};
            // The member may alias the ctor, so the generic it names is the one matched
            if (const auto module{object.as_opt<module_ref>()}) {
                const auto member{TRY(module_member(*module, name, *entry.owner, src))};
                if (const auto g{member.as_opt<generic_ref>()}) {
                    ctor_decl.emplace(g->fn->decl);
                    ctor_unit = g->fn->owner.get();
                }
            }
        }
    }

    if (!ctor_decl) { return stdx::option<ctor_call>{}; }
    return stdx::option<ctor_call>{
        ctor_call{.decl = *ctor_decl, .owner = ctor_unit, .args = rec.refs_field()}};
}

auto compilation::unify_impl_target(const impl_entry&        entry,
                                    gsl::span<const inst_id> params,
                                    inst_id                  call,
                                    sema::type&              target,
                                    impl_unification&        unified) -> result<bool> {
    const auto& m{*entry.owner->uir};
    const auto  n{nominal_of(target)};
    const auto  ctor{TRY(called_ctor(entry, call))};
    if (!n || !n->creator || !ctor) { return false; }
    const auto& creator{*n->creator};
    if (creator.owner.get() != ctor->owner.get() || creator.decl != ctor->decl) { return false; }

    // An argument naming a parameter binds it, a ctor call unifies with the instance passed,
    // and any other is fixed
    for (usize j{0}; j < ctor->args.size() && j < creator.bindings.size(); ++j) {
        ASSERT(creator.bindings[j].value, "a type constructor's arguments are known");
        const auto value{*creator.bindings[j].value};
        const auto arg{as_inst(ctor->args[j])};
        const auto param{arg ? std::ranges::find(params, *arg) : params.end()};
        if (param != params.end()) {
            // A parameter named twice takes one value
            auto& slot{unified.bound[static_cast<usize>(param - params.begin())]};
            if (slot && *slot != value) { return false; }
            slot.emplace(value);
            continue;
        }

        const bool nested{arg &&
                          (m.tag_of(*arg) == tag::call || m.tag_of(*arg) == tag::field_call)};
        if (nested && constants().is_type(value) && TRY(called_ctor(entry, *arg))) {
            if (!TRY(unify_impl_target(entry, params, *arg, constants().type_at(value), unified))) {
                return false;
            }
            continue;
        }
        unified.fixed = true;
    }
    return true;
}

auto compilation::impl_param_type(const impl_entry& entry, inst_id param)
    -> result<gsl::not_null<sema::type*>> {
    const auto&   m{*entry.owner->uir};
    record_reader p{m, m.data_of(param).pl.extra};
    p.skip_str();
    analyzer a{*this, *entry.owner};
    return a.signature_type(p.body_field(), m.src_of(param));
}

auto compilation::unify_impl_shape(const impl_entry&        entry,
                                   gsl::span<const inst_id> params,
                                   inst_id                  shape,
                                   sema::type&              target,
                                   impl_unification&        unified) -> result<bool> {
    const auto&   m{*entry.owner->uir};
    record_reader rec{m, m.data_of(shape).pl.extra};

    // A parameter written alone takes the value in its place, and one named twice takes one value
    const auto param_at{[&](ref arg) -> stdx::option<usize> {
        const auto inst{as_inst(arg)};
        const auto at{inst ? std::ranges::find(params, *inst) : params.end()};
        if (at == params.end()) { return stdx::none; }
        return static_cast<usize>(at - params.begin());
    }};
    const auto bind{[&](usize k, ip::index value) -> bool {
        auto& slot{unified.bound[k]};
        if (slot && *slot != value) { return false; }
        slot.emplace(value);
        return true;
    }};

    // An element is matched without the qualifiers its container gives it
    const auto element{[&](ref elem_ref, sema::type& elem) -> result<bool> {
        auto& value{*ctx_.pool.value_type(elem)};
        if (const auto k{param_at(elem_ref)}) { return bind(*k, value.get_ip_index()); }
        const auto inst{as_inst(elem_ref)};
        if (!inst || !is_impl_shape(m, *inst)) {
            unified.fixed = true;
            return true;
        }
        return unify_impl_shape(entry, params, *inst, value, unified);
    }};

    // `mut` asks for a mutable container, `volatile`, `mut?` and `align` are checked when built
    const auto container{[&](u32 bits, sema::type_kind kind) -> bool {
        if (target.get_kind() != kind) { return false; }
        if ((bits & flags::MUT) != 0 && target.is_constant()) { return false; }
        if ((bits & (flags::VOLATILE | flags::POLY)) != 0) { unified.fixed = true; }
        return true;
    }};

    switch (m.tag_of(shape)) {
    case tag::call:
    case tag::field_call: {
        const auto n{nominal_of(target)};
        if (!n || !n->creator) { return false; }
        return unify_impl_target(entry, params, shape, *n->type, unified);
    }
    case tag::ptr_type:
    case tag::ptr_type_aligned:
    case tag::ref_type:
    case tag::slice_type:
    case tag::slice_type_aligned: {
        const auto elem_ref{*rec.ref_field()};
        const auto bits{rec.u32_field()};
        const auto t{m.tag_of(shape)};
        if (t == tag::ptr_type_aligned || t == tag::slice_type_aligned) { unified.fixed = true; }
        const auto& data{target.get_data()};
        if (t == tag::ref_type) {
            if (!container(bits, sema::type_kind::REFERENCE)) { return false; }
            return element(elem_ref, data.as<sema::types::reference>().underlying);
        }
        if (t == tag::ptr_type || t == tag::ptr_type_aligned) {
            if (!container(bits, sema::type_kind::POINTER)) { return false; }
            return element(elem_ref, data.as<sema::types::pointer>().underlying);
        }
        if (!container(bits, sema::type_kind::SLICE)) { return false; }
        const auto& s{data.as<sema::types::slice>()};
        if ((bits & flags::SENTINEL) != 0 && !s.null_terminated) { return false; }
        return element(elem_ref, s.underlying);
    }
    case tag::array_type: {
        const auto len_ref{rec.ref_field()};
        const auto elem_ref{*rec.ref_field()};
        const auto bits{rec.u32_field()};
        if (!len_ref || !container(bits, sema::type_kind::ARRAY)) { return false; }
        const auto& arr{target.get_data().as<sema::types::array>()};
        if ((bits & flags::SENTINEL) != 0 && !arr.null_terminated) { return false; }
        if (const auto k{param_at(*len_ref)}) {
            auto& declared{*TRY(impl_param_type(entry, params[*k]))};
            if (!bind(*k, intern_int(constants(), big_int{u128{arr.len}}, declared))) {
                return false;
            }
        } else {
            unified.fixed = true;
        }
        return element(elem_ref, arr.underlying);
    }
    case tag::builtin: {
        // `@Int(...)` matches every integer of a width it can spell
        rec.skip_u32();
        const auto args{rec.refs_field()};
        if (target.get_kind() != sema::type_kind::INT) { return false; }
        const auto& info{target.get_data().as<sema::types::integer>()};
        const auto  desc{args.size() == 1 ? as_inst(args[0]) : stdx::none};
        std::vector<std::pair<std::string_view, ref>> given;
        if (args.size() == 2) {
            given = {{"signedness", args[0]}, {"bits", args[1]}};
        } else if (desc && m.tag_of(*desc) == tag::init_struct) {
            record_reader fields{m, m.data_of(*desc).pl.extra};
            fields.skip_ref();
            const auto count{fields.count()};
            for (u32 i{0}; i < count; ++i) {
                const auto name{fields.str_field()};
                given.emplace_back(name, *fields.ref_field());
            }
        } else {
            unified.fixed = true;
            return true;
        }

        const auto at{m.src_of(shape)};
        for (const auto& [name, value] : given) {
            const auto k{param_at(value)};
            if (!k || (name != "bits" && name != "signedness")) {
                unified.fixed = true;
                continue;
            }

            auto& declared{*TRY(impl_param_type(entry, params[*k]))};
            if (name == "bits") {
                const auto width{intern_int(constants(), big_int{u128{info.bits}}, declared)};
                if (!bind(*k, width)) { return false; }
                continue;
            }
            // The parameter is a `Signedness`, whose variants are named for the two
            TRY(require_fields(*entry.owner, at, declared));
            const auto en{declared.get_data().as_opt<sema::types::enum_t>()};
            const auto n{nominal_of(declared)};
            if (!en || !n) { return false; }
            const auto wanted{info.is_signed ? "signed" : "unsigned"};
            const auto variant{std::ranges::find(en->variant_names, wanted)};
            if (variant == en->variant_names.end()) { return false; }
            const auto index{static_cast<usize>(variant - en->variant_names.begin())};
            if (!bind(*k, intern_int(constants(), n->enum_values[index], declared))) {
                return false;
            }
        }
        return true;
    }
    default: unified.fixed = true; return true;
    }
}

auto compilation::impls_of(sema::type& target)
    -> result<std::vector<gsl::not_null<impl_instance*>>> {
    // A `mut` view of a nominal type, like an element of a `[]mut T`, has the type's impls
    if (const auto n{nominal_of(target)}; n && n->type.get() != &target) {
        return impls_of(*n->type);
    }

    // A reference is transparent, so `&T` has exactly `T`'s impls
    if (target.get_kind() == sema::type_kind::REFERENCE) {
        if (const auto pointee{sema::pointee_of(target)}) { return impls_of(*pointee); }
    }

    std::vector<gsl::not_null<impl_instance*>> found;
    for (const auto entry : impls_) { TRY(apply_impl(*entry, target, found)); }

    // A derive brings along every interface its interface requires
    for (const auto entry : impls_) {
        if (!derived_matches_.contains(impl_key{.entry = entry, .target = &target})) { continue; }
        const auto iface{TRY(impl_interface(*entry))};
        if (!iface) { continue; }
        std::vector<gsl::not_null<sema::type*>> required;
        if (const auto n{nominal_of(*iface)}) {
            for (const auto& more : interface_requirements(*n)) {
                required.emplace_back(more.type);
            }
        }
        for (usize i{0}; i < required.size(); ++i) {
            auto& wanted{*required[i]};
            if (const auto n{nominal_of(wanted)}) {
                for (const auto& more : interface_requirements(*n)) {
                    if (!std::ranges::contains(required, gsl::not_null{more.type.get()})) {
                        required.emplace_back(more.type);
                    }
                }
            }
            if (std::ranges::any_of(found,
                                    [&](const auto other) { return other->interface == wanted; })) {
                continue;
            }
            TRY(apply_impl(derived_requirement(*entry, wanted), target, found));
        }
    }

    // A derive of an interface the type also implements by hand gives way to the hand-written impl
    std::erase_if(found, [&](const auto applied) {
        if (!is_derived(*applied->entry) || applied->entry->derived_as) { return false; }
        const bool by_hand{std::ranges::any_of(found, [&](const auto other) {
            return other != applied && !is_derived(*other->entry) &&
                   other->interface == applied->interface;
        })};
        if (!by_hand) { return false; }
        const auto& u{*applied->entry->owner};
        const auto  shape{shape_of(*u.uir, applied->entry->inst)};
        DISCARD(report(u,
                       shape.interface.empty() ? u.uir->src_of(applied->entry->inst)
                                               : u.uir->src_of(shape.interface.back()),
                       sema::error::DUPLICATE_IMPL,
                       fmt::format("`{}` already implements `{}` by hand; drop it from the derive",
                                   ctx_.type_display_name(target),
                                   ctx_.type_display_name(*applied->interface))));
        impl_instances_.insert_or_assign(impl_key{.entry = applied->entry, .target = &target},
                                         stdx::none);
        return true;
    });

    // A blanket impl gives way to one written for the type, as a derive does to a hand-written one
    std::erase_if(found, [&](const auto applied) {
        if (!applied->interface || !is_blanket(*applied->entry)) { return false; }
        const bool specific{std::ranges::any_of(found, [&](const auto other) {
            return other != applied && !is_blanket(*other->entry) && other->interface &&
                   &*other->interface == &*applied->interface;
        })};
        if (!specific) { return false; }
        impl_instances_.insert_or_assign(impl_key{.entry = applied->entry, .target = &target},
                                         stdx::none);
        return true;
    });

    if (!found.empty()) { check_impls(target, found); }
    return found;
}

auto compilation::apply_impl(const impl_entry&                           entry,
                             sema::type&                                 target,
                             std::vector<gsl::not_null<impl_instance*>>& found) -> result<void> {
    const impl_key key{.entry = &entry, .target = &target};
    if (const auto known{impl_instances_.find(key)}; known != impl_instances_.end()) {
        if (known->second) { found.emplace_back(known->second.get()); }
        return {};
    }

    // A plain impl of a declaration still resolving, as `impl P` while `P`'s initializer looks up
    // another type's members, can't name a type made before it. It's matched again once it resolves
    if (resolving_target(entry)) { return {}; }

    // Evaluating the impl's target may ask for this type's impls again, as `impl C.N` looking
    // inside `C`, which doesn't count the impl still being matched
    impl_instances_.emplace(key, stdx::none);
    const auto params{TRY(impl_params_for(entry, target))};
    if (!params) { return {}; }

    // A derive written for this target brings its requirements along, whatever its fields hold
    if (is_derived(entry) && !entry.derived_as) { derived_matches_.insert(key); }

    auto& applied{*arena_.make<impl_instance>(impl_instance{
        .entry     = &entry,
        .target    = &target,
        .params    = std::move(*params),
        .interface = TRY(impl_interface(entry, *params)),
        .prefix    = impl_symbol_prefix(entry, target),
    })};

    // An instance the impl's `where` clause doesn't hold for isn't given the impl
    if (const auto wheres{impl_where(*entry.owner->uir, entry.inst)}; !wheres.empty()) {
        analyzer a{*this, *entry.owner};
        enter_impl(applied, a);
        if (TRY(a.failed_where_item(wheres))) { return {}; }
    }

    // Nor is an instance whose fields can't take a derived impl's defaults
    if (is_derived(entry) && !TRY(derived_fields_hold(applied))) { return {}; }
    if (!applied.params.empty() && !checking_bounds()) { note_bounded_impl(entry); }
    impl_instances_.insert_or_assign(key, applied);
    found.emplace_back(&applied);
    return {};
}

auto compilation::derived_requirement(const impl_entry& entry, sema::type& required)
    -> const impl_entry& {
    for (const auto& known : derived_requirements_) {
        if (known.base == &entry && known.required == &required) { return *known.entry; }
    }
    auto& made{*arena_.make<impl_entry>(impl_entry{
        .owner      = entry.owner,
        .decl       = entry.decl,
        .inst       = entry.inst,
        .derived_as = required,
    })};
    derived_requirements_.emplace_back<derived_requirement_entry>(
        {.base = &entry, .required = &required, .entry = &made});
    return made;
}

auto compilation::derived_fields_hold(impl_instance& applied) -> result<bool> {
    auto&       target{*applied.target};
    auto&       iface{*applied.interface};
    const auto& u{*applied.entry->owner};
    const auto& m{*u.uir};
    const auto  shape{shape_of(m, applied.entry->inst)};
    const auto& at{shape.interface.empty() ? m.src_of(applied.entry->inst)
                                           : m.src_of(shape.interface.back())};

    // A plain type's own derive is reported where it's written, an instance's leaves the impl off
    const bool reports{shape.params.empty() && !applied.entry->derived_as};
    const auto fail{[&](std::string why) -> result<bool> {
        if (reports) {
            DISCARD(report(u,
                           at,
                           sema::error::UNMET_BOUND,
                           fmt::format("`{}` can't derive `{}`: {}",
                                       ctx_.type_display_name(target),
                                       ctx_.type_display_name(iface),
                                       why)));
        }
        return false;
    }};

    // Every member must have a default, which is all a derived impl has
    if (const auto n{nominal_of(iface)}) {
        for (const auto& method : interface_methods(*n)) {
            record_reader fn{*n->owner->uir, n->owner->uir->data_of(method.func).pl.extra};
            fn.skip_body().skip_body().skip_body().skip_u32();
            if ((fn.u32_field() & flags::BODYLESS) == 0) { continue; }
            if (shape.params.empty() || !applied.entry->derived_as) {
                DISCARD(report(u,
                               at,
                               sema::error::MISSING_IMPL_METHOD,
                               fmt::format("`{}` can't be derived: method `{}` has no default",
                                           ctx_.type_display_name(iface),
                                           method.name)));
            }
            return false;
        }
        for (const auto& item : associated_items(*n->owner->uir, n->inst, true)) {
            if (item.defaulted) { continue; }
            DISCARD(report(u,
                           at,
                           sema::error::MISSING_IMPL_METHOD,
                           fmt::format("`{}` can't be derived: associated type `{}` has no default",
                                       ctx_.type_display_name(iface),
                                       item.name)));
            return false;
        }
    }

    const auto kind{target.get_kind()};
    if (kind == sema::type_kind::ENUM) { return true; }
    if (kind != sema::type_kind::STRUCT && kind != sema::type_kind::UNION) {
        return fail("only a struct, union or enum can be derived for");
    }

    TRY(require_fields(u, at, target));
    const auto st{target.get_data().as_opt<sema::types::struct_t>()};
    const auto un{target.get_data().as_opt<sema::types::union_t>()};
    const auto fields{st ? st->fields : un->fields};
    const auto names{st ? st->field_names : un->field_names};
    const auto markers{st ? st->field_markers : un->field_markers};
    const auto skip{TRY(prelude_type("Skip", u, at))};
    for (usize i{0}; i < fields.size(); ++i) {
        // A `void` variant has nothing to compare, and a skipped field is left out
        if (!fields[i]) { continue; }
        if (i < markers.size() && std::ranges::contains(markers[i], skip)) { continue; }
        if (TRY(implements(*fields[i], iface))) { continue; }
        return fail(fmt::format("{} `{}` is a '{}', which doesn't implement it",
                                st ? "field" : "variant",
                                i < names.size() ? names[i] : std::string_view{"?"},
                                ctx_.type_display_name(*fields[i])));
    }
    return true;
}

auto compilation::scan_impls(sema::type& target) -> result<void> {
    if (!scanned_impls_.insert(&target).second) { return {}; }
    DISCARD(TRY(impls_of(target)));
    return {};
}

auto compilation::impl_interface(const impl_entry& entry, gsl::span<const ip::index> params)
    -> result<stdx::option<sema::type&>> {
    if (entry.derived_as) { return stdx::option<sema::type&>{*entry.derived_as}; }
    const auto& m{*entry.owner->uir};
    const auto  shape{shape_of(m, entry.inst)};
    if (shape.interface.empty()) { return stdx::option<sema::type&>{}; }
    analyzer a{*this, *entry.owner};
    // An interface argument may name the impl's parameters, as in `impl(T: type) Eq(T) for Box(T)`
    for (usize k{0}; k < params.size() && k < shape.params.size(); ++k) {
        a.bind(shape.params[k], params[k]);
    }
    auto&    interface{*TRY(a.eval_type(shape.interface, m.src_of(entry.inst)))};
    if (interface.is_poison()) { return stdx::err{stop::POISON}; }
    if (interface.get_kind() != sema::type_kind::INTERFACE) {
        return report(*entry.owner,
                      m.src_of(entry.inst),
                      sema::error::TYPE_MISMATCH,
                      fmt::format("'impl X for T' needs X to be an interface, not '{}'",
                                  ctx_.type_display_name(interface)));
    }

    return stdx::option<sema::type&>{interface};
}

auto compilation::impl_symbol_prefix(const impl_entry& entry, sema::type& target) -> std::string {
    // A parameterized impl's methods are named for the instance they serve
    const auto n{nominal_of(target)};
    const auto shape{shape_of(*entry.owner->uir, entry.inst)};

    // A derived impl's methods never take a bare name, which a type's own function may want
    if (is_derived(entry)) {
        const auto iface{entry.derived_as ? nominal_of(*entry.derived_as) : stdx::none};
        const auto iface_name{
            iface && iface->declaring_decl
                ? iface->owner->uir->string(iface->owner->uir->decl_at(*iface->declaring_decl).name)
                : std::string_view{}};
        return fmt::format("derived{}{}{}#{}",
                           std::to_underlying(entry.inst),
                           iface_name.empty() ? "" : ".",
                           iface_name,
                           n ? n->symbol_prefix : std::string{});
    }

    // Qualify since two modules may implement the same interface at the same instruction
    if (!n) {
        return fmt::format("{}{}.{}#{}",
                           shape.params.empty() ? "impl" : "pimpl",
                           entry.owner->index,
                           std::to_underlying(entry.inst),
                           structural_symbol(target));
    }
    if (shape.params.empty()) { return {}; }
    return fmt::format("pimpl{}#{}", std::to_underlying(entry.inst), n->symbol_prefix);
}

auto compilation::structural_symbol(const sema::type& t) -> std::string {
    if (const auto n{nominal_of(t)}) { return n->symbol_prefix; }
    const auto  mut{t.is_constant() ? "" : "m"};
    const auto& data{t.get_data()};
    if (const auto s{data.as_opt<sema::types::slice>()}) {
        return fmt::format(
            "S{}{}.{}", mut, s->null_terminated ? "z" : "", structural_symbol(s->underlying));
    }
    if (const auto a{data.as_opt<sema::types::array>()}) {
        return fmt::format("A{}{}{}.{}",
                           a->len,
                           mut,
                           a->null_terminated ? "z" : "",
                           structural_symbol(a->underlying));
    }
    if (const auto p{data.as_opt<sema::types::pointer>()}) {
        return fmt::format("P{}.{}", mut, structural_symbol(p->underlying));
    }
    if (const auto r{data.as_opt<sema::types::reference>()}) {
        return fmt::format("R{}.{}", mut, structural_symbol(r->underlying));
    }
    return ctx_.type_display_name(t);
}

auto compilation::enter_impl(impl_instance& applied, analyzer& a) -> void {
    const auto shape{shape_of(*applied.entry->owner->uir, applied.entry->inst)};
    a.enter(impl_context(applied));
    for (usize i{0}; i < shape.params.size(); ++i) {
        a.bind(shape.params[i], operand{applied.params[i]});
    }
}

auto compilation::impl_context(impl_instance& applied) -> member_context {
    return member_context{
        .captures      = {},
        .self_type     = *applied.target,
        .symbol_prefix = applied.prefix,
        .scope         = nominal_of(*applied.target),
        .impl          = applied,
        .on_use        = !applied.params.empty(),
    };
}

auto compilation::impl_member(impl_instance& applied, std::string_view name, const source& use)
    -> result<stdx::option<operand>> {
    const auto& u{*applied.entry->owner};
    const auto& m{*u.uir};
    const auto  ns{m.namespace_of(applied.entry->inst)};
    if (ns) {
        for (const auto decl : ns->decls) {
            if (m.string(m.decl_at(decl).name) != name) { continue; }
            return stdx::option<operand>{TRY(analyze_impl_decl(applied, decl, use))};
        }
    }

    // A function the target declares itself meets the method, ahead of the interface's default
    if (const auto own{body_method_for(applied, name)}) {
        const auto& d{own->owner->owner->uir->decl_at(own->decl)};
        return stdx::option<operand>{TRY(analyze_member(*own->owner, own->decl, source{*d.node}))};
    }
    if (const auto method{TRY(default_method(applied, name))}) { return method; }
    return default_associated(applied, name, use);
}

auto compilation::default_associated(impl_instance&   applied,
                                     std::string_view name,
                                     const source&    use) -> result<stdx::option<operand>> {
    if (!applied.interface) { return stdx::option<operand>{}; }
    const auto iface{nominal_of(*applied.interface)};
    if (!iface) { return stdx::option<operand>{}; }

    // An associated type or constant the impl leaves out takes the interface's default
    const auto&   m{*iface->owner->uir};
    record_reader rec{m, m.data_of(iface->inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto item{rec.str_field()};
            rec.skip_body();
            const auto fallback{rec.body_field()};
            if (item != name || fallback.empty()) { continue; }
            return stdx::option<operand>{TRY(associated_value(*iface, stdx::none, name, use))};
        }
    }

    return stdx::option<operand>{};
}

auto compilation::default_method(impl_instance& applied, std::string_view name)
    -> result<stdx::option<operand>> {
    if (!applied.interface) { return stdx::option<operand>{}; }
    const auto iface{nominal_of(*applied.interface)};
    if (!iface) { return stdx::option<operand>{}; }

    const auto&   u{*iface->owner};
    const auto&   m{*u.uir};
    record_reader rec{m, m.data_of(iface->inst).pl.extra};
    for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
    rec.skip_body();
    for (u32 list{0}; list < 2; ++list) {
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            rec.skip_str().skip_body().skip_body();
        }
    }

    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto method{rec.str_field()};
        rec.skip_u32();
        const auto signature{rec.body_field()};
        rec.skip_body();
        if (method != name) { continue; }
        if (const auto known{applied.defaults.find(i)}; known != applied.defaults.end()) {
            return stdx::option<operand>{known->second};
        }

        // A method reading the interface's associated items closes over them
        auto func{yielded_inst(m, signature)};
        if (!func) { return stdx::option<operand>{}; }
        std::vector<ip::index> captures;
        if (m.tag_of(*func) == tag::closure) {
            captures = TRY(associated_captures(*iface, *func, applied, m.src_of(*func)));
            record_reader closure{m, m.data_of(*func).pl.extra};
            func = as_inst(*closure.ref_field());
        }

        if (!func || m.tag_of(*func) != tag::func) { return stdx::option<operand>{}; }

        record_reader fn{m, m.data_of(*func).pl.extra};
        fn.skip_body().skip_body().skip_body().skip_u32();
        if ((fn.u32_field() & flags::BODYLESS) != 0) { return stdx::option<operand>{}; }

        // A plain impl's default is named in the impl's scope, like the methods it writes out
        auto member{impl_context(applied)};
        member.captures = std::move(captures);
        const auto&       impl_unit{*applied.entry->owner};
        const std::string symbol{applied.prefix.empty()
                                     ? TRY(scoped_symbol(impl_unit, applied.entry->inst, method))
                                     : fmt::format("{}.{}", applied.prefix, method)};
        member.symbol = symbol;
        const auto owner_decl{*iface->declaring_decl};
        const auto value{TRY(declare_function(u, owner_decl, *func, member))};
        applied.defaults.emplace(i, value);
        return stdx::option<operand>{value};
    }

    return stdx::option<operand>{};
}

auto analyzer::analyze_interface_decl(inst_id inst) -> result<operand> {
    if (!is_comptime()) {
        return comp_.report(u_,
                            src_of(inst),
                            sema::error::TYPE_USED_AS_VALUE,
                            "An interface is a type, so it is declared with `const`");
    }

    auto& n{comp_.declare_nominal(u_, inst, sema::type_kind::INTERFACE)};

    // Only a `dyn`'s name reads the payload, so it lists only the associated items' names
    if (n.state == nominal_state::DECLARED) {
        auto&         ctx{comp_.ctx()};
        record_reader rec{record(inst)};
        for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }
        rec.skip_body();
        std::array<gsl::span<std::string_view>, 2> names;
        for (auto& list : names) {
            const auto count{rec.count()};
            list = make_uninit_span<std::string_view>(ctx.arena, count);
            for (u32 i{0}; i < count; ++i) {
                list[i] = comp_.lasting_name(rec.str_field());
                rec.skip_body().skip_body();
            }
        }

        n.type->resolve<sema::type::data_t>(sema::types::interface_t{
            .method_sigs        = {},
            .method_src_indices = {},
            .method_names       = {},
            .method_is_pub      = {},
            .requirement_count  = 0,
            .assoc_type_names   = names[0],
            .assoc_const_names  = names[1],
            .ast_methods        = {},
            .ast_assoc_types    = {},
            .ast_assoc_consts   = {},
            .enclosing          = *u_.source,
        });
    }

    n.state = nominal_state::RESOLVED;
    if (!n.declaring_decl) { n.declaring_decl = declaring_; }
    return interned_type(*n.type);
}

} // namespace ghoti::sema::analysis
