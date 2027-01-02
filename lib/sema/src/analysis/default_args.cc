#include "default_args.hh"

#include <algorithm>
#include <array>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "arguments.hh"
#include "ast/attributes.hh"
#include "calls.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "generics.hh"
#include "impls.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// Whether the parameter in the place `i` of `fn` takes a slot of its own when it is called
[[nodiscard]] auto has_slot(const instance& fn, usize i) -> bool {
    return fn.bindings.empty() || fn.bindings[i].has_slot;
}

[[nodiscard]] auto params_of(const instance& fn) -> std::vector<inst_id> {
    const auto&   m{*fn.owner->uir};
    record_reader rec{m, m.data_of(fn.func).pl.extra};
    return analysis::params_of(m, rec.body_field());
}

} // namespace

auto default_args::is_known(ref value) const -> bool {
    const auto inst{as_inst(value)};
    if (!inst) { return true; }
    const auto held{a_.values_.find(*inst)};
    if (held != a_.values_.end() && a_.comptime_value(held->second)) { return true; }
    const auto t{a_.mod().tag_of(*inst)};
    return (t == tag::init_struct || t == tag::init_array) &&
           std::ranges::all_of(fields_given(a_.mod(), *inst),
                               [&](const auto& field) { return is_known(field.second); });
}

auto default_args::is_own(ref named) const -> bool {
    const auto& m{a_.mod()};
    auto        at{as_inst(named)};
    while (at) {
        // What a borrow leads to isn't of the one that holds it
        const auto type{a_.type_held(inst_ref(*at))};
        if (type && types::pointee_of(*type)) { return false; }
        // What `&.{ 1, 2 }` slices has no type of its own, and is stored with the program
        if (!type && is_known(inst_ref(*at))) { return false; }
        const auto known{a_.values_.find(*at)};
        if (known != a_.values_.end() && a_.comptime_value(known->second)) { return false; }
        switch (const auto t{m.tag_of(*at)}; t) {
        case tag::load:
        case tag::move:      at = as_inst(m.data_of(*at).un.operand); break;
        case tag::elem_val:  at = as_inst(m.data_of(*at).bin.lhs); break;
        case tag::field_ptr:
        case tag::field_val:
        case tag::elem_ptr:  at = as_inst(*a_.record(*at).ref_field()); break;
        case tag::decl_val:
        case tag::capture:   return false;
        default:             return true;
        }
    }
    return false;
}

auto default_args::lends_own(gsl::span<const inst_id> body) const -> bool {
    const auto& m{a_.mod()};
    return std::ranges::any_of(body, [&](inst_id inst) {
        const auto t{m.tag_of(inst)};
        const bool names{t == tag::ref_of || t == tag::address_of || t == tag::slice};
        if (names) {
            // A slice of a slice is of what that one already leads to
            const auto of{*a_.record(inst).ref_field()};
            const auto type{t == tag::slice ? a_.type_held(of) : stdx::none};
            const bool leads{
                type && (types::pointee_of(*type) || type->get_kind() == types::type_kind::SLICE)};
            if (!leads && is_own(of)) { return true; }
        }
        const auto how{a_.receiver_uses_.find(inst)};
        if (t == tag::field_call && how != a_.receiver_uses_.end() &&
            how->second != ast::type_modifier::modifier::VALUE &&
            is_own(*a_.record(inst).ref_field())) {
            return true;
        }
        bool lends{false};
        uir::each_operand(
            m,
            inst,
            [&](ref r) {
                lends = lends ||
                        (a_.borrowed_args_.contains(analyzer::borrowed_key(inst, r)) && is_own(r));
            },
            [&](gsl::span<const inst_id> nested) { lends = lends || lends_own(nested); });
        return lends;
    });
}

auto default_args::bind_defaults(gsl::span<const inst_id> params) -> result<void> {
    const auto& target{a_.fn_->fills->target};
    const auto  given{a_.fn_->fills->given};
    usize       slot{a_.fn_->params.size()};

    std::vector<gsl::span<const inst_id>> ran;
    for (usize i{given}; i < params.size(); ++i) {
        const auto    param{params[i]};
        record_reader p{a_.record(param)};
        p.skip_str();
        const auto type_body{p.body_field()};
        const auto fallback{p.body_field()};
        // Nothing is left for a pack behind what was left off
        if ((p.u32_field() & flags::PARAM_PACK) != 0) { break; }
        if (target && !target->bindings.empty() && target->bindings[i].value) {
            const auto known{*target->bindings[i].value};
            if (a_.is_comptime()) {
                a_.values_.insert_or_assign(param, operand{known});
            } else {
                TRY(a_.bind_comptime_param(param, known));
            }
            if (has_slot(*target, i)) { ++slot; }
            continue;
        }

        const auto out{TRY(a_.analyze_body(fallback))};
        ran.emplace_back(fallback);
        // One that never returns, such as `@panic(...)`, leaves nothing to call with
        if (!out.yielded) {
            return a_.check_default_moves(ran, params) ? result<void>{} : stdx::err{stop::POISON};
        }
        const auto& at{a_.src_of(fallback.back())};
        if (!a_.fn_->sealed) {
            auto& own{a_.fn_->fills->borrows_own};
            own.resize(params.size());
            own[i] = lends_own(fallback);
        }
        auto&      type{target ? *target->params[slot++]
                               : *TRY(a_.signature_type(type_body, a_.src_of(param)))};
        const auto value{
            TRY(a_.coerce_to(*out.yielded, type, at, {.what = analyzer::use_site::kind::STORE}))};
        if (a_.is_comptime()) {
            a_.values_.insert_or_assign(param, operand{TRY(a_.require_comptime(value, at))});
            continue;
        }
        // A later default may borrow it, so it is kept where it can be
        const auto kept{a_.spill(TRY(a_.as_runtime(value, at)), type, false)};
        a_.values_.insert_or_assign(
            param, slot_value{.address = kept.address, .type = &type, .is_mutable = true});
        // The function drops what it is given, so a default's own value isn't dropped here too
        const std::array handed{a_.mod().data_of(fallback.back()).un.operand};
        for (const auto part : drops{a_}.parts_of(handed)) {
            std::erase(a_.temp_scopes_.back().made, part);
        }
    }
    return a_.check_default_moves(ran, params) ? result<void>{} : stdx::err{stop::POISON};
}

auto default_args::check_unused() -> void {
    const auto params{params_of(*a_.fn_)};
    if (!a_.fn_->bindings.empty() || params.size() != a_.fn_->params.size()) { return; }
    for (usize i{0}; i < params.size(); ++i) {
        record_reader p{a_.record(params[i])};
        p.skip_str().skip_body();
        const auto fallback{p.body_field()};
        if (fallback.empty()) { continue; }
        const auto outer{std::exchange(a_.in_default_, true)};
        const auto restore{gsl::finally([&] { a_.in_default_ = outer; })};
        DISCARD(a_.in_scratch([&] -> result<void> {
            const auto  out{TRY(a_.analyze_body(fallback))};
            const auto& at{a_.src_of(fallback.back())};
            // Turning it into the parameter's type may copy what it names
            if (out.yielded) {
                DISCARD(TRY(a_.coerce_to(*out.yielded,
                                         *a_.fn_->params[i],
                                         at,
                                         {.what = analyzer::use_site::kind::STORE})));
            }
            DISCARD(a_.check_default_moves(std::array{fallback}, params));
            // What the body borrows is noted apart from this
            const auto kept{a_.fn_->borrows};
            a_.check_borrows(fallback, true);
            a_.fn_->borrows = kept;
            return {};
        }));
    }
}

auto default_args::call_target(instance& target, gsl::span<const inst_id> params, const source& src)
    -> result<operand> {
    std::vector<operand> values;
    for (usize i{0}; i < params.size(); ++i) {
        if (!has_slot(target, i)) { continue; }
        if (!target.bindings.empty() && target.bindings[i].pack_size) { break; }
        if (!target.bindings.empty() && target.bindings[i].value) {
            values.emplace_back(a_.comp_.constants().intern(ip::undefined_value{},
                                                            a_.builtin(types::type_kind::TYPE)));
            continue;
        }
        values.emplace_back(TRY(a_.resolve_value(inst_ref(params[i]), src)));
    }
    // A closure's helper is given what the closure captured, which it hands on
    a_.call_env_ = a_.own_env_;
    return calls{a_}.call_with(target, std::move(values), src, false);
}

auto default_args::call_method(gsl::span<const inst_id> params, const source& src)
    -> result<operand> {
    std::vector<ref> args;
    std::ranges::transform(params | std::views::drop(1), std::back_inserter(args), inst_ref);
    const auto object{TRY(a_.resolve(inst_ref(params.front()), src))};
    const auto made{
        TRY(dyn_objects{a_}.call_dyn(a_.fn_->func, object, a_.fn_->fills->method, args, src))};
    ASSERT(made, "a helper through a `dyn` takes one first");
    return *made;
}

auto default_args::run_helper() -> result<void> {
    const auto& target{a_.fn_->fills->target};
    const auto& src{a_.src_of(a_.fn_->func)};
    const auto  params{params_of(*a_.fn_)};
    a_.set_location(src);
    a_.body_hints_.emplace_back(stdx::none);
    a_.safety_scopes_.emplace_back();
    a_.temp_scopes_.emplace_back<analyzer::temp_scope>(
        {.marker = a_.fn_->func, .made = {}, .known = a_.is_comptime()});
    const auto done{gsl::finally([&] {
        a_.temp_scopes_.pop_back();
        a_.safety_scopes_.pop_back();
        a_.body_hints_.pop_back();
    })};
    TRY(bind_defaults(params));
    if (a_.terminated()) { return {}; }

    a_.set_location(src);
    const auto result{target ? TRY(call_target(*target, params, src))
                             : TRY(call_method(params, src))};
    if (a_.terminated()) { return {}; }

    // What the defaults made lasts as long as the call does
    auto& ret{*a_.fn_->return_type};
    if (a_.is_comptime()) {
        const auto index{TRY(a_.require_comptime(result, src))};
        TRY(drops{a_}.drop_made(a_.temp_scopes_.back().made, a_.fn_->func, src));
        a_.jump_.emplace(analyzer::jump::kind::RETURN, stdx::none, operand{index});
        return {};
    }
    // Nothing after the call could release what a default only lent it
    for (const auto temp : a_.temp_scopes_.back().made) {
        auto& type{a_.type_of(a_.values_.at(temp))};
        if (TRY(comp::drops{a_.comp_}.must_release(type, true))) {
            drops{a_}.report_unreleased(type, {.made = a_.src_of(temp)});
        }
    }
    const bool empty{ret.get_kind() == types::type_kind::VOID_};
    const auto returned{empty ? stdx::none
                              : stdx::option<gir::value>{TRY(a_.as_runtime(result, src))}};
    TRY(drops{a_}.drop_made(a_.temp_scopes_.back().made, a_.fn_->func, src));
    if (returned) {
        a_.builder_.emit_return(*returned);
    } else {
        a_.builder_.emit_return();
    }
    return {};
}

auto comp::default_args::helper_for(instance& target, usize given, const unit& u, const source& src)
    -> result<stdx::option<instance&>> {
    // An `extern` function has no defaults
    if (target.is_extern()) { return stdx::option<instance&>{}; }
    const auto params{params_of(target)};
    if (given >= params.size() || !fills_defaults(*target.owner->uir, target.func, given)) {
        return stdx::option<instance&>{};
    }
    if (const auto known{known_helper(target, target.symbol, given)}) { return known; }
    // It gives what the function does, which its body may have to say
    TRY(c_.infer_return(target, u, src));

    usize slots{0};
    for (usize i{0}; i < given; ++i) { slots += has_slot(target, i) ? 1U : 0U; }
    auto& ret{target.generator ? *target.generator->type : *target.return_type};
    auto& fn{make(target, given, slots, ret)};
    fn.wraps.emplace(target);
    fn.fills->target.emplace(target);
    c_.default_helpers_[&target].emplace_back(&fn);
    return stdx::option<instance&>{fn};
}

auto comp::default_args::symbol_of(std::string_view like, usize given) -> std::string {
    return fmt::format("{}@default{}", like, given);
}

auto comp::default_args::known_helper(const instance&  target,
                                      std::string_view like,
                                      usize            given) const -> stdx::option<instance&> {
    const auto made{c_.default_helpers_.find(&target)};
    if (made == c_.default_helpers_.end()) { return stdx::none; }
    const auto symbol{symbol_of(like, given)};
    const auto known{std::ranges::find(
        made->second, symbol, [](const auto fn) -> const auto& { return fn->symbol; })};
    return known != made->second.end() ? stdx::option<instance&>{**known} : stdx::none;
}

auto comp::default_args::make(instance like, usize given, usize slots, types::type& ret)
    -> instance& {
    const auto span{c_.ctx_.pool.get_many_unsafe(slots)};
    for (usize i{0}; i < slots; ++i) { span[i] = like.params[i]; }

    // `@src()` as a default is where the call is, which a tracked function is told as well
    sema::resolved_attributes attributes{};
    attributes.track_caller = comp::entry::tracks_caller(like) ||
                              asks_its_place(*like.owner->uir, like.func, given, false);
    attributes.testing      = like.attributes && like.attributes->testing;

    auto& fn{*c_.instances_.emplace_back(c_.arena_.make<instance>(std::move(like)))};
    fn.symbol = symbol_of(fn.symbol, given);
    fn.type   = &c_.ctx_.get_function(span, ret, false, ast::calling_convention::AUTO, false);
    if (fn.env) { fn.type = &c_.with_environment(*fn.type, *fn.env->type); }
    fn.params.erase(fn.params.begin() + static_cast<idiff>(slots), fn.params.end());
    fn.return_type   = &ret;
    fn.linkage       = gir::linkage::INTERNAL;
    fn.weak          = false;
    fn.queued        = false;
    fn.analyzed      = false;
    fn.sealed        = false;
    fn.infers_return = false;
    fn.attributes    = std::move(attributes);
    fn.generator.reset();
    fn.made_at.reset();
    fn.called_at.reset();
    fn.reach.reset();
    fn.borrows.reset();
    fn.fills.emplace(default_fill{.given = given});
    return fn;
}

auto comp::default_args::helper_of(impl_instance&          applied,
                                   const interface_method& method,
                                   instance&               target,
                                   usize                   given,
                                   const unit&             u,
                                   const source&           src) -> result<stdx::option<instance&>> {
    const auto  iface{c_.nominal_of(*applied.interface)};
    const auto& m{*iface->owner->uir};
    if (target.env || !target.bindings.empty() || given >= target.params.size() ||
        !fills_defaults(m, method.func, given)) {
        return stdx::option<instance&>{};
    }
    // One method may be several interfaces', each with defaults of its own
    auto symbol{
        fmt::format("{}@{}", target.symbol, comp::generics{c_}.mangle_type(*applied.interface))};
    if (const auto known{known_helper(target, symbol, given)}) { return known; }
    TRY(c_.infer_return(target, u, src));

    // The defaults are read where the interface writes them, for the type that implements it
    auto member{comp::impls{c_}.impl_context(applied)};
    if (method.closure) {
        auto read{TRY(comp::dyn{c_}.method_captures(
            *iface, *method.closure, applied, stdx::none, m.src_of(*method.closure)))};
        member.captures      = std::move(read.captures);
        member.pack_captures = std::move(read.pack_captures);
    }
    auto like{target};
    like.symbol        = std::move(symbol);
    like.owner         = iface->owner;
    like.decl          = iface->declaring_decl.value_or(m.root_namespace().decls.front());
    like.func          = method.func;
    like.source_name   = method.name;
    like.captures      = std::move(member.captures);
    like.pack_captures = std::move(member.pack_captures);
    like.self_type     = member.self_type;
    like.scope         = member.scope;
    like.impl          = member.impl;
    like.bounds = c_.bounds_within(iface->bounds,
                                   {held_bound{.subject = applied.target, .iface = iface->type}});
    auto& ret{target.generator ? *target.generator->type : *target.return_type};
    auto& fn{make(std::move(like), given, given, ret)};
    fn.wraps.emplace(target);
    fn.fills->target.emplace(target);
    c_.default_helpers_[&target].emplace_back(&fn);
    return stdx::option<instance&>{fn};
}

auto comp::default_args::helper_through(nominal&                                 iface,
                                        const interface_method&                  method,
                                        std::vector<gsl::not_null<types::type*>> params,
                                        types::type&                             ret,
                                        member_context member) -> instance& {
    const auto  given{params.size()};
    const auto& m{*iface.owner->uir};
    auto symbol{fmt::format("{}.{}", comp::generics{c_}.mangle_type(*params.front()), method.name)};
    if (const auto known{c_.instances_by_symbol_.find(symbol_of(symbol, given))};
        known != c_.instances_by_symbol_.end()) {
        return *known->second;
    }
    auto& fn{make(
        instance{
            .owner         = iface.owner,
            .decl          = iface.declaring_decl.value_or(m.root_namespace().decls.front()),
            .func          = method.func,
            .symbol        = std::move(symbol),
            .type          = &ret,
            .params        = std::move(params),
            .return_type   = &ret,
            .source_name   = std::string{method.name},
            .captures      = std::move(member.captures),
            .pack_captures = std::move(member.pack_captures),
            .self_type     = member.self_type,
        },
        given,
        given,
        ret)};
    fn.fills->method = method.name;
    c_.instances_by_symbol_.emplace(fn.symbol, &fn);
    return fn;
}

auto comp::default_args::reads(const instance& helper) -> std::vector<std::vector<usize>> {
    std::vector<std::vector<usize>> out;
    const auto                      params{params_of(helper)};
    const auto&                     m{*helper.owner->uir};
    for (const auto param : params) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body();
        const auto fallback{p.body_field()};
        const auto gives{fallback.empty() || out.size() < helper.fills->given
                             ? stdx::none
                             : as_inst(m.data_of(fallback.back()).un.operand)};
        out.emplace_back(gives ? params_read(m, *gives, params) : std::vector<usize>{});
    }
    return out;
}

} // namespace ghoti::sema::analysis
