#include "method_sets.hh"

#include <algorithm>
#include <functional>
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

#include "ast/id.hh"
#include "bounded_bodies.hh"
#include "calls.hh"
#include "dyn.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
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
#include "types/aggregates.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "types/vectors.hh"

namespace ghoti::sema::analysis {

auto method_sets::of(types::type& owner, std::string_view name, const source& src) const
    -> result<stdx::option<method_set>> {
    // The type's own comes first, whatever its impls give
    comp::impls impls{a_.comp_};
    if (TRY(impls.has_own(a_.u_, owner, name))) { return stdx::option<method_set>{}; }

    iface_list interfaces;
    for (const auto applied : TRY(impls.impls_seen_from(a_.u_, owner, name))) {
        if (applied->interface) { interfaces.emplace_back(applied->interface.raw()); }
    }
    if (!related(interfaces, name)) { return stdx::option<method_set>{}; }
    const auto found{TRY(impls.interface_bound_method(
        a_.u_,
        owner,
        name,
        interfaces.empty() ? stdx::option<types::type&>{}
                           : stdx::option<types::type&>{*interfaces.front()}))};
    if (found == comp::impls::bound_method::UNRELATED) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::AMBIGUOUS_METHOD,
            fmt::format(
                "`{}` gets a member `{}` from impls of interfaces two constructors make, so "
                "nothing tells which is meant; name the interface",
                a_.comp_.ctx().type_display_name(owner),
                name));
    }
    const bool open{found == comp::impls::bound_method::ONE_CONSTRUCTOR};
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

auto method_sets::returning(const method_set&                                set,
                            gsl::span<const ref>                             args,
                            gsl::span<const u32>                             pack_mask,
                            bool                                             on_value,
                            const std::function<result<bool>(types::type&)>& gives,
                            const source& src) const -> result<iface_list> {
    const auto values{TRY(operands_of(args, pack_mask, src))};
    auto       found{TRY(by_arguments(set, values, on_value, src)).interfaces};
    iface_list kept;
    for (const auto iface : found) {
        const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
        const auto fn{member.as_opt<function_ref>()};
        if (fn && TRY(gives(fn->fn->type->get_data().as<types::function>().return_type))) {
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

auto method_sets::writes_receiver(const method_set& set, const source& src) const -> result<bool> {
    const auto writes{[](stdx::option<ast::type_modifier::modifier> how) {
        const ast::type_modifier self{how.value_or(ast::type_modifier::modifier::VALUE)};
        return self.is_mutable_ref() || self.is_mutable_ptr() || self.is_poly();
    }};
    for (const auto iface : set.interfaces) {
        const auto member{TRY(a_.interface_member_of(*set.owner, *iface, set.name, src))};
        const auto fn{member.as_opt<function_ref>()};
        const auto g{member.as_opt<generic_ref>()};
        if ((fn && writes(fn->fn->self_modifier)) ||
            (g && writes(a_.self_modifier_of(*g->fn->owner, g->fn->func)))) {
            return true;
        }
    }
    if (!set.open) { return false; }
    const auto written{
        TRY(comp::impls{a_.comp_}.interface_bound_functions(a_.u_, *set.owner, set.name))};
    return std::ranges::any_of(written, [&](const auto& found) {
        return writes(a_.self_modifier_of(*found.first, found.second));
    });
}

auto method_sets::taking(const method_set&    set,
                         gsl::span<const ref> args,
                         gsl::span<const u32> pack_mask,
                         bool                 on_value,
                         const source&        src) const -> result<iface_list> {
    const auto values{TRY(operands_of(args, pack_mask, src))};
    return best_of(set, {set.interfaces.begin(), set.interfaces.end()}, values, on_value, src);
}

auto method_sets::best_of(const method_set&        set,
                          const iface_list&        interfaces,
                          gsl::span<const operand> args,
                          bool                     on_value,
                          const source&            src) const -> result<iface_list> {
    iface_list kept;
    auto       best{fit::NONE};
    for (const auto iface : interfaces) {
        const auto level{TRY(fit_of_method(set, *iface, args, on_value, src))};
        if (level == fit::NONE || level < best) { continue; }
        if (level > best) { kept.clear(); }
        best = level;
        kept.emplace_back(iface);
    }
    return kept;
}

auto method_sets::best_lent(const operand& arg, const iface_list& among, const source& src) const
    -> result<iface_list> {
    iface_list kept;
    auto       best{fit::NONE};
    for (const auto type : among) {
        auto&      param{a_.comp_.ctx().get_reference(types::mut::CONSTANT, *type)};
        const auto level{TRY(fit_of(arg, param, src))};
        if (level == fit::NONE || level < best) { continue; }
        if (level > best) { kept.clear(); }
        best = level;
        kept.emplace_back(type);
    }
    return kept;
}

auto method_sets::report_unpicked(const method_set& set, const source& src, bool called) const
    -> stdx::err<stop> {
    const iface_list all(set.interfaces.begin(), set.interfaces.end());
    const auto       shown{a_.comp_.ctx().type_display_name(*set.owner)};
    if (called) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::AMBIGUOUS_METHOD,
            fmt::format("only the type of its result tells which `{0}` this calls; call "
                        "`{1}.{0}(...)` where that type is known, or give the name it was called "
                        "by a function type",
                        set.name,
                        shown));
    }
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
        const auto solved{TRY(comp::impls{a_.comp_}.interfaces_by_arguments(
            a_.u_, *set.owner, set.name, given, on_value))};
        // An impl only a result can finish counts where what it takes is known to fit
        for (const auto& waiting : solved.waiting) {
            bool fits{true};
            for (usize i{0}; fits && i < args.size() && i < waiting.size(); ++i) {
                fits = !waiting[i] || TRY(fit_of(args[i], *waiting[i], src)) != fit::NONE;
            }
            needs_result = needs_result || fits;
        }
        for (const auto iface : solved.interfaces) {
            if (!std::ranges::contains(interfaces, iface)) { interfaces.emplace_back(iface); }
        }
    }

    picked out{.interfaces = TRY(best_of(set, interfaces, args, on_value, src))};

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

auto method_sets::fit_of_method(const method_set&        set,
                                types::type&             iface,
                                gsl::span<const operand> args,
                                bool                     on_value,
                                const source&            src) const -> result<fit> {
    const auto member{TRY(a_.interface_member_of(*set.owner, iface, set.name, src))};
    std::vector<stdx::option<types::type&>> params;
    bool                                    has_self{false};
    // What only a call would tell of a generic's parameters doesn't count for or against it
    bool open_ended{false};
    if (const auto fn{member.as_opt<function_ref>()}) {
        has_self = fn->fn->self_modifier.has_value();
        for (const auto param : fn->fn->params) { params.emplace_back(*param); }
    } else if (const auto g{member.as_opt<generic_ref>()}) {
        has_self   = a_.self_modifier_of(*g->fn->owner, g->fn->func).has_value();
        params     = fixed_params_of(*g->fn);
        open_ended = true;
    } else {
        return args.empty() ? fit::EXACT : fit::NONE;
    }

    const usize skipped{on_value && has_self ? 1UZ : 0UZ};
    if (args.size() + skipped > params.size() && !open_ended) { return fit::NONE; }
    auto level{fit::EXACT};
    for (usize i{0}; i < args.size() && i + skipped < params.size(); ++i) {
        const auto& param{params[i + skipped]};
        if (!param) { continue; }
        level = std::min(level, TRY(fit_of(args[i], *param, src)));
        if (level == fit::NONE) { break; }
    }
    return level;
}

auto method_sets::fixed_params_of(const generic_fn& g) const
    -> std::vector<stdx::option<types::type&>> {
    const auto&                             m{*g.owner->uir};
    record_reader                           rec{m, m.data_of(g.func).pl.extra};
    const auto                              params{params_of(m, rec.body_field())};
    std::vector<stdx::option<types::type&>> fixed(params.size());
    comp::bounded_bodies                    bodies{a_.comp_};
    bodies.with_stand_ins([&] {
        analyzer sig{a_.comp_, *g.owner};
        sig.enter(member_context{.captures      = g.captures,
                                 .pack_captures = g.pack_captures,
                                 .self_type     = g.self_type,
                                 .scope         = g.scope,
                                 .impl          = g.impl,
                                 .bounds        = g.bounds});
        for (usize i{0}; i < params.size(); ++i) {
            record_reader p{m, m.data_of(params[i]).pl.extra};
            const auto    name{p.str_field()};
            const auto    type_body{p.body_field()};
            p.skip_body();
            const auto bits{p.u32_field()};
            if ((bits & flags::PARAM_PACK) != 0) { return; }
            const auto written{written_type(m, type_body)};
            if (written == well_known::type_type) {
                const auto& stand_in{bodies.make_stand_in(*g.owner, name, g.name)};
                sig.bind(params[i], operand{stand_in.get_ip_index()});
                continue;
            }
            if ((bits & flags::PARAM_SELF) != 0 || type_body.empty() ||
                written == well_known::auto_type || is_auto_pattern(m, type_body)) {
                continue;
            }
            const auto type{sig.signature_type(type_body, m.src_of(params[i]))};
            if (!type) { continue; }
            if ((bits & flags::PARAM_COMPTIME) != 0) {
                sig.bind(params[i], operand{bodies.unknown_value(name, **type)});
            }
            if (!bodies.stand_in_within(**type)) { fixed[i].emplace(**type); }
        }
    });
    return fixed;
}

auto method_sets::fit_of(const operand& arg, types::type& param, const source& src) const
    -> result<fit> {
    auto& given{a_.type_of(arg)};
    if (param.is_poison() || given.is_poison()) { return stdx::err{stop::POISON}; }

    // What has no type of its own is lent to a `&T` as the `T` it fits
    const bool untyped{a_.awaits_type(arg) || arg.is<merge_ref>() ||
                       types::is_comptime_numeric(given.get_kind())};
    if (untyped && param.get_kind() == types::type_kind::REFERENCE && param.is_constant() &&
        types::pointee_of(param)->get_kind() != types::type_kind::REFERENCE) {
        const auto lent{TRY(fit_of(arg, *types::pointee_of(param), src))};
        return lent == fit::NONE ? fit::NONE : fit::CONVERTS;
    }
    // An array lends the slice of it that a `&[]T` reads
    if (given.get_kind() == types::type_kind::ARRAY &&
        param.get_kind() == types::type_kind::REFERENCE && param.is_constant() &&
        types::pointee_of(param)->get_kind() == types::type_kind::SLICE) {
        return fit_of(arg, *types::pointee_of(param), src);
    }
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
    // `.name` is a variant or a member, which another enum may not have, and `.name(x)` calls one
    const auto kind{target.get_kind()};
    const auto literal{[&]() -> stdx::option<enum_literal> {
        if (const auto named{arg.as_opt<enum_literal>()}) { return *named; }
        const auto call{arg.as_opt<implicit_call>()};
        if (!call || a_.mod().tag_of(call->inst) != tag::call) { return stdx::none; }
        const auto callee{as_inst(*a_.record(call->inst).ref_field())};
        const bool names{callee && a_.mod().tag_of(*callee) == tag::implicit_access};
        return names ? stdx::option<enum_literal>{enum_literal{*callee}} : stdx::none;
    }()};
    if (literal && (kind == types::type_kind::ENUM || kind == types::type_kind::STRUCT ||
                    kind == types::type_kind::UNION)) {
        TRY(a_.comp_.require_fields(a_.u_, src, target));
        const auto name{a_.literal_name(*literal)};
        const auto en{target.get_data().as_opt<types::enum_t>()};
        const auto un{target.get_data().as_opt<types::union_t>()};
        return (en && std::ranges::contains(en->variant_names, name)) ||
               (un && std::ranges::contains(un->field_names, name)) ||
               TRY(a_.has_direct_member(target, name));
    }
    const auto init{arg.as_opt<anon_init>()};
    if (!init) { return true; }

    // Each value given has to fit where it goes
    const auto each_fits{[&](gsl::span<const operand> values, const auto& type_at) -> result<bool> {
        for (usize i{0}; i < values.size(); ++i) {
            if (TRY(fit_of(values[i], type_at(i), src)) == fit::NONE) { return false; }
        }
        return true;
    }};
    const auto t{a_.mod().tag_of(init->inst)};
    if (t == tag::init_array) {
        const auto values{TRY(initializers{a_}.positional_operands(init->inst, src))};
        const auto arr{target.get_data().as_opt<types::array>()};
        const auto tuple{types::tuple_of(target)};
        if (arr) {
            return arr->len.known() == stdx::option<usize>{values.size()} &&
                   TRY(each_fits(values, [&](usize) -> types::type& { return arr->underlying; }));
        }
        if (tuple) {
            return tuple->fields.size() == values.size() &&
                   TRY(each_fits(values,
                                 [&](usize i) -> types::type& { return tuple->type_at(i); }));
        }
        if (const auto vec{types::vector_of(target)}) {
            return vec->len.known() == stdx::option<usize>{values.size()} &&
                   TRY(each_fits(values, [&](usize) -> types::type& { return vec->underlying; }));
        }
        // A type that names its fields takes none by position
        return false;
    }
    if (t != tag::init_struct) { return true; }

    TRY(a_.comp_.require_fields(a_.u_, src, target));
    const auto st{target.get_data().as_opt<types::struct_t>()};
    const auto ut{target.get_data().as_opt<types::union_t>()};
    // Anything else has no field to name
    if (!st && !ut) { return a_.record(init->inst).skip_ref().count() == 0; }
    std::vector<usize>   at;
    std::vector<operand> values;
    auto                 rec{a_.record(init->inst)};
    rec.skip_ref();
    for (u32 i{0}, count{rec.count()}; i < count; ++i) {
        const auto name{rec.str_field()};
        values.emplace_back(TRY(a_.resolve(*rec.ref_field(), src)));
        const auto found{index_of(st ? gsl::span<const std::string_view>{st->field_names}
                                     : gsl::span<const std::string_view>{ut->field_names},
                                  name)};
        if (!found) { return false; }
        at.emplace_back(*found);
    }
    // A field it leaves out needs a default
    if (st) {
        const auto defaults{TRY(initializers{a_}.field_defaults(target))};
        for (usize i{0}; i < st->field_names.size(); ++i) {
            if (!std::ranges::contains(at, i) && (i >= defaults.size() || !defaults[i].present())) {
                return false;
            }
        }
    }
    return each_fits(values, [&](usize i) -> types::type& {
        return st ? st->type_at(at[i]) : ut->type_at(at[i]);
    });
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
