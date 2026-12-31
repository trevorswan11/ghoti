#include "default_args.hh"

#include <algorithm>
#include <ranges>
#include <string>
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
#include "entry.hh"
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
        if ((t == tag::ref_of || t == tag::address_of) && is_own(*a_.record(inst).ref_field())) {
            return true;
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
    const auto& target{*a_.fn_->fills->target};
    const auto  given{a_.fn_->fills->given};
    usize       slot{a_.fn_->params.size()};
    for (usize i{given}; i < params.size(); ++i) {
        const auto    param{params[i]};
        record_reader p{a_.record(param)};
        p.skip_str().skip_body();
        const auto fallback{p.body_field()};
        // Nothing is left for a pack behind what was left off
        if ((p.u32_field() & flags::PARAM_PACK) != 0) { break; }
        if (!target.bindings.empty() && target.bindings[i].value) {
            const auto known{*target.bindings[i].value};
            if (a_.is_comptime()) {
                a_.values_.insert_or_assign(param, operand{known});
            } else {
                TRY(a_.bind_comptime_param(param, known));
            }
            if (has_slot(target, i)) { ++slot; }
            continue;
        }

        const auto out{TRY(a_.analyze_body(fallback))};
        ASSERT(out.yielded, "a default is an expression");
        const auto& at{a_.src_of(fallback.back())};
        if (!a_.fn_->sealed) {
            auto& own{a_.fn_->fills->borrows_own};
            own.resize(params.size());
            own[i] = lends_own(fallback);
        }
        auto&      type{*target.params[slot++]};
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
    }
    return {};
}

auto default_args::run_helper() -> result<void> {
    auto&       target{*a_.fn_->fills->target};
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

    a_.set_location(src);
    std::vector<operand> values;
    for (usize i{0}; i < params.size(); ++i) {
        const bool typed{!target.bindings.empty() && target.bindings[i].value.has_value()};
        if (!has_slot(target, i)) { continue; }
        if (!target.bindings.empty() && target.bindings[i].pack_size) { break; }
        if (typed) {
            values.emplace_back(a_.comp_.constants().intern(ip::undefined_value{},
                                                            a_.builtin(types::type_kind::TYPE)));
            continue;
        }
        values.emplace_back(TRY(a_.resolve_value(inst_ref(params[i]), src)));
    }
    const auto result{TRY(calls{a_}.call_with(target, std::move(values), src, false))};
    if (a_.terminated()) { return {}; }

    // What the defaults made lasts as long as the call does
    auto& ret{*a_.fn_->return_type};
    if (a_.is_comptime()) {
        const auto index{TRY(a_.require_comptime(result, src))};
        TRY(drops{a_}.drop_made(a_.temp_scopes_.back().made, a_.fn_->func, src));
        a_.jump_.emplace(analyzer::jump::kind::RETURN, stdx::none, operand{index});
        return {};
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
    const auto params{params_of(target)};
    if (target.env || given >= params.size() ||
        !fills_defaults(*target.owner->uir, target.func, given)) {
        return stdx::option<instance&>{};
    }
    auto&      made{c_.default_helpers_[&target]};
    const auto known{std::ranges::find(made, given, [](const auto& one) { return one.first; })};
    if (known != made.end()) { return stdx::option<instance&>{*known->second}; }
    // It gives what the function does, which its body may have to say
    TRY(c_.infer_return(target, u, src));

    usize slots{0};
    for (usize i{0}; i < given; ++i) { slots += has_slot(target, i) ? 1U : 0U; }
    auto&      ret{target.generator ? *target.generator->type : *target.return_type};
    const auto span{c_.ctx_.pool.get_many_unsafe(slots)};
    for (usize i{0}; i < slots; ++i) { span[i] = target.params[i]; }
    auto& type{c_.ctx_.get_function(span, ret, false, ast::calling_convention::AUTO, false)};

    // `@src()` as a default is where the call is, which a tracked function is told as well
    const auto& m{*target.owner->uir};
    const bool tracked{comp::entry::tracks_caller(target) || asks_its_place(m, target.func, given)};
    sema::resolved_attributes attributes{};
    attributes.track_caller = tracked;
    attributes.testing      = target.attributes && target.attributes->testing;

    auto& fn{*c_.instances_.emplace_back(c_.arena_.make<instance>(target))};
    fn.symbol        = fmt::format("{}@default{}", target.symbol, given);
    fn.type          = &type;
    fn.params        = {target.params.begin(), target.params.begin() + static_cast<idiff>(slots)};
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
    fn.wraps.emplace(target);
    fn.fills.emplace(default_fill{.target = &target, .given = given});
    c_.default_helpers_[&target].emplace_back(given, &fn);
    return stdx::option<instance&>{fn};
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
