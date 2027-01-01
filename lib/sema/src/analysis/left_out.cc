#include "left_out.hh"

#include <algorithm>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "arguments.hh"
#include "ast/id.hh"
#include "bounded_bodies.hh"
#include "calls.hh"
#include "decls.hh"
#include "drops.hh"
#include "dyn.hh"
#include "members.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

auto left_out::waits(generic_fn&                     g,
                     gsl::span<const call_arg>       args,
                     const call_shape&               shape,
                     const source&                   src,
                     const source&                   callee_src,
                     const stdx::option<gir::value>& env) -> result<stdx::option<cast_ref>> {
    const auto  none{stdx::option<cast_ref>{}};
    const usize self{shape.has_self ? 1UZ : 0UZ};
    if (!a_.calling_ || args.size() < self) { return none; }
    const auto t{a_.mod().tag_of(*a_.calling_)};
    if (t != tag::call && t != tag::field_call) { return none; }

    // One that writes every parameter leaves nothing out
    const auto given{args.subspan(self)};
    const auto total{shape.params - self};
    if (!shape.has_pack && given.size() >= total) { return none; }
    const auto& returned{comp::left_out{a_.comp_}.shape_of(g)};
    if (returned.params.empty()) { return none; }
    const auto listed{comp::left_out{a_.comp_}.leading(g)};
    if (listed.any_defaulted()) {
        const auto first{listed.written_by(given.size())};
        if (!first || *first == listed.params.size() || returned.given == 0) { return none; }
        for (usize i{*first}; *first > 0 && i < listed.params.size(); ++i) {
            if (!listed.defaulted[i]) { return too_few(g, *first, i, callee_src); }
        }
        return wait(
            g, args, self, *first, listed.params.size() - *first, shape, src, callee_src, env);
    }
    const auto leading{returned.params.size()};

    const auto fits{[&](usize count) -> result<bool> {
        if (shape.has_pack ? count + 1 >= total : count == total) { return true; }
        if (count >= total) { return false; }
        return fills_defaults(*g.owner->uir, g.func, count + self);
    }};

    // A first argument that is a type was written for the first parameter, when that takes one
    const auto& pool{a_.comp_.constants()};
    const auto  first{given.empty() ? stdx::none : a_.comptime_value(given.front().value)};
    const bool  takes_type{pool.is_type(returned.params.front())};
    if (first && pool.is_type(*first) && takes_type) { return none; }
    if ((given.empty() || !takes_type) && TRY(fits(given.size()))) { return none; }
    if (!TRY(fits(given.size() + leading))) { return none; }

    return wait(g, args, self, 0, leading, shape, src, callee_src, env);
}

auto left_out::wait(generic_fn&                     g,
                    gsl::span<const call_arg>       args,
                    usize                           self,
                    usize                           first,
                    usize                           leading,
                    const call_shape&               shape,
                    const source&                   src,
                    const source&                   callee_src,
                    const stdx::option<gir::value>& env) -> stdx::option<cast_ref> {
    // A `T` given for a `&T` is lent, which what drops it asks before the call is made
    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    for (usize i{self + first}; i < args.size() && i + leading < params.size(); ++i) {
        if (args[i].written && takes_reference(m, params[i + leading]) &&
            a_.type_of(args[i].value).get_kind() != types::type_kind::REFERENCE) {
            a_.note_borrowed_argument(*args[i].written);
        }
    }

    a_.waiting_calls_.emplace_back(waiting_call{
        .g          = &g,
        .inst       = *a_.calling_,
        .args       = {args.begin(), args.end()},
        .leading    = leading,
        .self       = self,
        .first      = first,
        .src        = src,
        .callee_src = callee_src,
        .env        = env,
        .receiver   = shape.receiver,
        .comptime   = a_.is_comptime(),
    });
    return stdx::option<cast_ref>{
        cast_ref{.inst = *a_.calling_, .waiting = static_cast<u32>(a_.waiting_calls_.size() - 1)}};
}

auto left_out::fill(generic_fn&            g,
                    std::vector<call_arg>& args,
                    bool                   has_self,
                    const source&          callee_src) -> result<void> {
    const auto  listed{comp::left_out{a_.comp_}.leading(g)};
    const usize self{has_self ? 1UZ : 0UZ};
    // One made for its destination has marked those it doesn't say already
    if (!listed.any_defaulted() || args.size() < self ||
        std::ranges::any_of(args, &call_arg::left_off)) {
        return {};
    }
    const auto first{listed.written_by(args.size() - self)};
    if (!first || *first == listed.params.size()) { return {}; }
    for (usize i{*first}; i < listed.params.size(); ++i) {
        if (!listed.defaulted[i]) { return too_few(g, *first, i, callee_src); }
    }
    args.insert(args.begin() + static_cast<idiff>(self + *first),
                listed.params.size() - *first,
                call_arg{.value = a_.void_value(), .left_off = true});
    if (a_.calling_) { note(*a_.calling_, listed.params.size() - *first, *first); }
    return {};
}

auto left_out::note(inst_id call, usize count, usize first) -> void {
    a_.left_out_.insert_or_assign(call, std::pair{count, first});
    if (const auto node{a_.src_of(call).as_opt<ast::node_id>()}; node && a_.comp_.indexing(a_.u_)) {
        a_.u_.source->index.note_left_out(node->get_index(), {.count = count, .first = first});
    }
}

auto left_out::too_few(generic_fn& g, usize written, usize lacking, const source& src)
    -> stdx::err<stop> {
    const auto&              m{*g.owner->uir};
    const auto               listed{comp::left_out{a_.comp_}.leading(g)};
    std::vector<std::string> names;
    for (const auto param : listed.params) {
        record_reader p{m, m.data_of(param).pl.extra};
        names.emplace_back(fmt::format("`{}`", p.str_field()));
    }
    const auto name{called_name(g)};
    if (written == 0) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("cannot infer {} of `{}` here; write it first, or give what takes the "
                        "result a type",
                        names[lacking],
                        name));
    }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::ARITY_MISMATCH,
        fmt::format("`{}` takes {} first, and only {} given here; {} has no default",
                    name,
                    fmt::join(names, " and "),
                    written == 1 ? names.front() + " is" : fmt::format("the first {} are", written),
                    names[lacking]));
}

auto left_out::keep_made(inst_id inst, operand result) -> analysis::result<operand> {
    for (const auto body : a_.running_ | std::views::reverse) {
        const auto at{std::ranges::find(body, inst)};
        if (at == body.end()) { continue; }
        result = TRY(drops{a_}.keep_unused(body, static_cast<usize>(at - body.begin()), result));
        // A condition's temporaries ended already, handing what it gave to what tests it
        const bool handed_on{std::any_of(at + 1, body.end(), [&](inst_id next) {
            if (a_.mod().tag_of(next) != tag::drop_temps || !a_.values_.contains(next)) {
                return false;
            }
            auto rec{a_.record(next)};
            rec.skip_ref();
            const auto carried{rec.refs_field()};
            const auto bits{rec.u32_field()};
            return (bits & flags::TEMPS_END) != 0 && (bits & flags::TEMPS_KEPT) == 0 &&
                   std::ranges::contains(carried, inst_ref(inst));
        })};
        if (handed_on && !a_.temp_scopes_.empty()) {
            std::erase(a_.temp_scopes_.back().made, inst);
        }
        break;
    }
    return result;
}

auto left_out::call_as(const cast_ref& cast, stdx::option<types::type&> target, const source& src)
    -> result<operand> {
    auto        w{a_.waiting_calls_[*cast.waiting]};
    const auto& ctx{a_.comp_.ctx()};
    const auto  unwraps{unwraps_between(cast.inst, w.inst)};
    const auto  listed{comp::left_out{a_.comp_}.leading(*w.g)};
    const auto  has_default{
        [&](usize i) { return listed.any_defaulted() && listed.defaulted[w.first + i]; }};
    const bool untyped{!target || target->get_kind() == types::type_kind::AUTO ||
                       target->get_kind() == types::type_kind::UNDEFINED};
    // Asked for again with no type, it is what its defaults made of it
    if (w.made && w.made->comptime == a_.is_comptime() &&
        (untyped || w.made->type == target.raw())) {
        return w.made->value;
    }
    bool all{true};
    for (usize i{0}; i < w.leading; ++i) { all = all && has_default(i); }
    if (untyped && !all) {
        return a_.comp_.report(
            a_.u_,
            w.src,
            sema::error::TYPE_MISMATCH,
            fmt::format("cannot infer {} of `{}` here; write it first, as in `{}`, or give the "
                        "result a type",
                        names_left_out(w),
                        called_name(*w.g),
                        written_out(w)));
    }
    if (target && target->is_poison()) { return stdx::err{stop::POISON}; }

    comp::left_out solver{a_.comp_};
    const auto&    shape{solver.shape_of(*w.g)};
    auto           values{untyped ? std::vector<stdx::option<ip::index>>(shape.params.size())
                                  : solver.solve(a_.u_, shape, unwraps.size(), *target, src)};
    values.erase(values.begin(),
                 values.begin() + static_cast<idiff>(std::min(w.first, values.size())));
    values.resize(w.leading);
    // Each is what the result says, and else its default
    std::vector<call_arg> leading;
    for (usize i{0}; i < w.leading; ++i) {
        if (values[i]) {
            leading.emplace_back(call_arg{.value = operand{*values[i]}});
            continue;
        }
        if (!has_default(i)) {
            return a_.comp_.report(
                a_.u_,
                w.src,
                sema::error::TYPE_MISMATCH,
                fmt::format(
                    "`{}` returns '{}'{}, which gives no {} where a '{}' is used; write `{}`",
                    generic_source_name(*w.g),
                    ctx.type_display_name(*shape.type),
                    unwraps.empty() ? "" : " before it is unwrapped",
                    names_left_out(w),
                    ctx.type_display_name(*target),
                    written_out(w)));
        }
        leading.emplace_back(call_arg{.value = a_.void_value(), .left_off = true});
    }
    w.args.insert(
        w.args.begin() + static_cast<isize>(w.self + w.first), leading.begin(), leading.end());
    note(w.inst, leading.size(), w.first);

    // A method called on what waits hides where its result goes
    const auto                  around{a_.calling_};
    const auto                  defaulted{a_.defaulted_types_.size()};
    const stdx::option<inst_id> hidden_by{
        untyped && around && a_.mod().tag_of(*around) == tag::field_call &&
                as_inst(*a_.record(*around).ref_field()) == cast.inst
            ? around
            : stdx::none};
    auto result{TRY([&] -> analysis::result<operand> {
        const auto outer{std::exchange(a_.calling_, w.inst)};
        const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
        const auto call{[&] {
            a_.receiver_first_ = w.receiver;
            return a_.call_generic(*w.g, w.args, w.src, w.callee_src, w.env);
        }};
        const auto made{[&] {
            if (w.how) { return calls{a_}.called_as(*w.how, w.src, call); }
            return call();
        }};
        if (!w.comptime || a_.is_comptime()) { return made(); }
        const auto scope{a_.comptime_scope()};
        return made();
    }())};
    for (auto& given : a_.defaulted_types_ | std::views::drop(defaulted)) {
        if (given.call == w.inst) { given.hidden_by = hidden_by; }
    }
    drops{a_}.note_released(w.inst);
    if (w.receiver_mut) { result = TRY(a_.resolve_poly_result(result, *w.receiver_mut, w.src)); }

    // Each `?` reads its operand through the instruction it is of, which now has a value
    auto made{w.inst};
    for (const auto inst : unwraps) {
        a_.values_.insert_or_assign(made, result);
        const auto outer{std::exchange(a_.calling_, stdx::none)};
        const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
        result = TRY(unwrap{a_}.unwrap_value(inst, result));
        made   = inst;
    }
    if (untyped) {
        result = TRY(keep_made(cast.inst, result));
        if (!a_.comp_.speculating() && !a_.scratch_) {
            a_.values_.insert_or_assign(cast.inst, result);
            a_.waiting_calls_[*cast.waiting].made.emplace(waiting_call::outcome{
                .type = &a_.type_of(result), .comptime = a_.is_comptime(), .value = result});
        }
        return result;
    }
    // What it gives may still not be what is wanted, as a `[2]T` isn't a `[3]u8`
    result = TRY(a_.coerce_to(result, *target, src, {.what = analyzer::use_site::kind::STORE}));
    // Kept for whoever asks again, unless what made it is undone
    if (!a_.comp_.speculating() && !a_.scratch_) {
        a_.waiting_calls_[*cast.waiting].made.emplace(waiting_call::outcome{
            .type = target.raw(), .comptime = a_.is_comptime(), .value = result});
    }
    return result;
}

auto left_out::note_settled(inst_id                   call,
                            const generic_fn&         g,
                            const instance&           made,
                            gsl::span<const call_arg> args) const -> void {
    const auto left{a_.left_out_.find(call)};
    const auto node{a_.src_of(call).as_opt<ast::node_id>()};
    // What one instance of a generic settles isn't what the others do
    const bool shared{a_.is_made_for_types()};
    if (left == a_.left_out_.end() || !node || shared || !a_.comp_.indexing(a_.u_)) { return; }
    auto&      source{*a_.u_.source};
    const auto written{source.ast.get_as_opt<ast::call_expr>(*node)};
    if (!written) { return; }
    const auto dot{source.ast.get_as_opt<ast::dot_expr>(written->function)};
    const auto named{dot ? ast::node_id{dot->member} : ast::node_id{written->function}};

    const auto& m{*g.owner->uir};
    const auto  listed{comp::left_out{a_.comp_}.leading(g)};
    const auto [count, first]{left->second};
    std::vector<sema::index::module_index::settled_parameter> settled;
    record_reader                                             rec{m, m.data_of(g.func).pl.extra};
    const auto params{params_of(m, rec.body_field())};
    for (usize i{first}; i < first + count && i < listed.params.size(); ++i) {
        const auto place{
            static_cast<usize>(std::ranges::find(params, listed.params[i]) - params.begin())};
        if (place >= made.bindings.size() || !made.bindings[place].value) { continue; }
        const auto    value{*made.bindings[place].value};
        record_reader p{m, m.data_of(listed.params[i]).pl.extra};
        const auto&   pool{a_.comp_.constants()};
        const auto    number{pool.is_type(value) ? stdx::none : int_of(pool, value)};
        settled.emplace_back(sema::index::module_index::settled_parameter{
            .name       = std::string{p.str_field()},
            .value      = number ? number->to_string() : a_.comp_.display_value(value),
            .by_default = place < args.size() && args[place].left_off,
        });
    }
    source.index.note_settled(named.get_index(), std::move(settled));
}

auto left_out::made_from(ref value) const -> std::vector<inst_id> {
    std::vector<inst_id> out;
    auto                 at{as_inst(value)};
    while (at && !std::ranges::contains(out, *at)) {
        out.emplace_back(*at);
        switch (a_.mod().tag_of(*at)) {
        case tag::load:
        case tag::move:       at = as_inst(a_.mod().data_of(*at).un.operand); break;
        case tag::unwrap:
        case tag::field_call: at = as_inst(*a_.record(*at).ref_field()); break;
        case tag::let_value:  {
            auto rec{a_.record(*at)};
            rec.skip_str().skip_ref();
            at = as_inst(*rec.ref_field());
            break;
        }
        default: return out;
        }
    }
    return out;
}

auto left_out::explain_default(const types::type&           from,
                               const types::type&           target,
                               stdx::option<ref>            value,
                               std::vector<diagnostic_fix>& fixes) const
    -> stdx::option<diagnostic_note> {
    const auto made_by{value ? made_from(*value) : std::vector<inst_id>{}};
    const auto given{
        std::ranges::find_if(a_.defaulted_types_ | std::views::reverse, [&](const auto& one) {
            const bool gave{!value || (one.call && std::ranges::contains(made_by, *one.call))};
            return gave && types::is_same_unqualified(*one.type, from);
        })};
    if (given == a_.defaulted_types_.rend() || !given->call) { return stdx::none; }
    auto       note{given->note};
    const auto call{a_.comp_.span_of(a_.u_, a_.src_of(*given->call))};
    if (given->hidden_by) {
        auto rec{a_.record(*given->hidden_by)};
        rec.skip_ref();
        const auto method{rec.str_field()};
        note.text += fmt::format(", as `.{}()` hides where the result goes", method);
        // `.unwrap()` is `!` for all that has both
        const auto around{a_.comp_.span_of(a_.u_, a_.src_of(*given->hidden_by))};
        if (method == "unwrap") {
            fixes.emplace_back(diagnostic_fix{
                .title = "Unwrap with `!`, which lets the result's type show",
                .edits = {fix_edit{.span = {call.end, around.end}, .replacement = "!"}},
            });
        }
    }
    // Writing it means writing each before it, so only the first left out can be alone
    const auto left{a_.left_out_.find(*given->call)};
    const auto place{left != a_.left_out_.end() ? left->second.second : 0UZ};
    const auto first{a_.arg_src(a_.src_of(*given->call), place)};
    if (first && place == given->at) {
        const auto name{a_.comp_.ctx().type_display_name(target)};
        const auto at{a_.comp_.span_of(a_.u_, *first).start};
        fixes.emplace_back(diagnostic_fix{
            .title = place == 0 ? fmt::format("Write `{}` as the first argument", name)
                                : fmt::format("Write `{}` for `{}`", name, given->param),
            .edits = {fix_edit{.span = {at, at}, .replacement = name + ", "}},
        });
    }
    return note;
}

auto left_out::explain_landing(generic_fn&               g,
                               gsl::span<const call_arg> args,
                               usize                     at,
                               const source&             src,
                               usize                     errors) const -> void {
    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    written{static_cast<usize>(
        std::ranges::count_if(args, [](const auto& arg) { return !arg.left_off; }))};
    const auto    listed{comp::left_out{a_.comp_}.leading(g)};
    const auto    leading{std::ranges::find(listed.params, params[at])};
    // Only a call that leaves something off may have meant it for a later one
    if (!listed.any_defaulted() || leading == listed.params.end() || written >= params.size()) {
        return;
    }
    const auto name_of{[&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        return std::string{p.str_field()};
    }};
    // What the call writes, with the names of the parameters it skipped where they go
    const auto               self{params.size() - listed.params.size() - listed.rest.most -
                                  (listed.rest.open ? 1UZ : 0UZ)};
    const auto               receiver{a_.binding_receiver_ ? 1UZ : 0UZ};
    std::vector<std::string> shown;
    for (usize i{receiver}; i < written; ++i) {
        if (i == at) {
            for (auto skipped{leading}; skipped != listed.params.end(); ++skipped) {
                shown.emplace_back(name_of(*skipped));
            }
        }
        const auto arg{a_.arg_src(src, i - receiver)};
        if (!arg) { return; }
        const auto span{a_.comp_.span_of(a_.u_, *arg)};
        shown.emplace_back(a_.u_.source->source_between(span.start, span.end));
    }
    if (at < self) { return; }
    a_.comp_.note_last_error(errors,
                             {.text = fmt::format("this argument is for `{}`; written in full, the "
                                                  "call is `{}({})`",
                                                  name_of(params[at]),
                                                  called_name(g),
                                                  fmt::join(shown, ", ")),
                              .at   = stdx::none});
}

auto left_out::check_partly_written(generic_fn&               g,
                                    gsl::span<const call_arg> args,
                                    bool                      has_self,
                                    const source&             callee_src) -> result<void> {
    const auto  listed{comp::left_out{a_.comp_}.leading(g)};
    const usize self{has_self ? 1UZ : 0UZ};
    if (listed.params.size() < 2 || args.size() < self) { return {}; }
    const auto written{listed.written_by(args.size() - self)};
    const auto first{args.size() > self ? a_.comptime_value(args[self].value) : stdx::none};
    if (!written || *written == 0 || *written == listed.params.size() || !first ||
        !a_.comp_.constants().is_type(*first)) {
        return {};
    }
    return too_few(g, *written, *written, callee_src);
}

auto left_out::unwraps_between(inst_id outer, inst_id call) const -> std::vector<inst_id> {
    std::vector<inst_id> between;
    for (auto at{outer}; at != call;) {
        ASSERT(a_.mod().tag_of(at) == tag::unwrap, "only an unwrap hands on a call that waits");
        between.emplace_back(at);
        at = *as_inst(*a_.record(at).ref_field());
    }
    std::ranges::reverse(between);
    return between;
}

auto left_out::written_out(const waiting_call& w) const -> std::string {
    const auto&              m{*w.g->owner->uir};
    std::vector<std::string> listed;
    record_reader            rec{m, m.data_of(w.g->func).pl.extra};
    const auto               params{params_of(m, rec.body_field())};
    const auto               leading{comp::left_out{a_.comp_}.leading(*w.g)};
    // Those after the last that needs one are its defaults
    usize needed{0};
    for (usize i{0}; i < w.leading; ++i) {
        const auto place{w.first + i};
        if (place >= leading.defaulted.size() || !leading.defaulted[place]) { needed = i + 1; }
    }
    for (usize i{0}; i < params.size(); ++i) {
        const bool left{i >= w.self + w.first + needed && i < w.self + w.first + w.leading};
        if (i < w.self || left || listed.size() == w.first + needed + w.args.size() - w.self) {
            continue;
        }
        record_reader p{m, m.data_of(params[i]).pl.extra};
        listed.emplace_back(p.str_field());
    }
    return fmt::format("{}({})", called_name(*w.g), fmt::join(listed, ", "));
}

auto left_out::names_left_out(const waiting_call& w) const -> std::string {
    const auto&              m{*w.g->owner->uir};
    std::vector<std::string> names;
    record_reader            rec{m, m.data_of(w.g->func).pl.extra};
    const auto               params{params_of(m, rec.body_field())};
    const auto               leading{comp::left_out{a_.comp_}.leading(*w.g)};
    for (usize i{0}; i < w.leading; ++i) {
        const auto place{w.first + i};
        if (place < leading.defaulted.size() && leading.defaulted[place]) { continue; }
        record_reader p{m, m.data_of(params[place + w.self]).pl.extra};
        names.emplace_back(fmt::format("`{}`", p.str_field()));
    }
    return fmt::format("{}", fmt::join(names, " and "));
}

auto comp::left_out::promised(const generic_fn& g) const -> stdx::option<promised_method> {
    if (!g.impl || !g.impl->interface) { return stdx::none; }
    const auto iface{c_.nominal_of(*g.impl->interface)};
    if (!iface) { return stdx::none; }
    const auto& m{*g.owner->uir};
    const auto  methods{dyn::interface_methods(*iface)};
    const auto  met{
        std::ranges::find(methods, m.string(m.decl_at(g.decl).name), &interface_method::name)};
    if (met == methods.end()) { return stdx::none; }
    return promised_method{.iface = iface.raw(), .method = *met};
}

auto comp::left_out::leading(const generic_fn& g) const -> leading_params {
    auto       own{leading_of(*g.owner->uir, g.func)};
    const auto met{own.params.empty() ? stdx::none : promised(g)};
    if (!met) { return own; }
    const auto theirs{leading_of(*met->iface->owner->uir, met->method.func)};
    for (usize i{0}; i < std::min(own.defaulted.size(), theirs.defaulted.size()); ++i) {
        own.defaulted[i] = own.defaulted[i] || theirs.defaulted[i];
    }
    return own;
}

auto comp::left_out::shape_of(generic_fn& g) -> const result_shape& {
    if (const auto known{c_.result_shapes_.find(&g)}; known != c_.result_shapes_.end()) {
        return *known->second;
    }
    // Asked again while it is worked out, it gives nothing to leave out
    auto& shape{*c_.arena_.make<result_shape>()};
    c_.result_shapes_.emplace(&g, &shape);

    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    const auto    ret{rec.body_field()};
    const auto    written{written_type(m, ret)};
    // A frame isn't what its function writes it returns, and an inferred result says nothing
    if (g.dispatch || ret.empty() || frame_kind_of(m, g.func) || written == well_known::auto_type ||
        written == well_known::type_type) {
        return shape;
    }

    bounded_bodies{c_}.with_stand_ins([&] {
        analyzer sig{c_, *g.owner};
        sig.enter(member_context{.captures      = g.captures,
                                 .pack_captures = g.pack_captures,
                                 .self_type     = g.self_type,
                                 .scope         = g.scope,
                                 .impl          = g.impl,
                                 .bounds        = g.bounds});
        std::vector<ip::index> leading;
        std::vector<operand>   bound;
        for (const auto param : params) {
            record_reader p{m, m.data_of(param).pl.extra};
            const auto    name{p.str_field()};
            const auto    type_body{p.body_field()};
            const auto    fallback{p.body_field()};
            const auto    bits{p.u32_field()};
            if ((bits & flags::PARAM_SELF) != 0) {
                const auto how{static_cast<ast::type_modifier::modifier>(p.u32_field())};
                const auto self{members{c_}.self_param_type({.self_type = g.self_type}, how)};
                if (!self) { return; }
                sig.bind(param, operand{gir::value{gir::local_id{}, *self}});
                bound.emplace_back(gir::value{gir::local_id{}, *self});
                continue;
            }
            if ((bits & flags::PARAM_COMPTIME) == 0 || (bits & flags::PARAM_PACK) != 0) { break; }
            const auto takes{written_type(m, type_body)};
            if (takes == well_known::type_type) {
                leading.emplace_back(
                    bounded_bodies{c_}.make_stand_in(*g.owner, name, g.name).get_ip_index());
            } else {
                const bool untyped{type_body.empty() || takes == well_known::auto_type};
                // An `auto` with a default is of the type of that, or could be anything
                const auto met{untyped && fallback.empty() ? promised(g) : stdx::none};
                if (untyped && fallback.empty() && !met) { break; }
                const auto before{c_.speculate()};
                const auto given{met ? sig.promised_default(*met, g, bound, source{m.src_of(param)})
                                 : untyped ? sig.eval_comptime(fallback)
                                           : result<operand>{operand{ip::index{}}}};
                if (!given) {
                    c_.abandon(before);
                    break;
                }
                const auto declared{untyped
                                        ? result<gsl::not_null<types::type*>>{&sig.type_of(*given)}
                                        : sig.signature_type(type_body, m.src_of(param))};
                if (!declared) { break; }
                if ((*declared)->get_kind() == types::type_kind::TYPE) {
                    leading.emplace_back(
                        bounded_bodies{c_}.make_stand_in(*g.owner, name, g.name).get_ip_index());
                } else {
                    leading.emplace_back(bounded_bodies{c_}.unknown_value(name, **declared));
                }
            }
            sig.bind(param, operand{leading.back()});
            bound.emplace_back(leading.back());
        }
        if (leading.empty()) { return; }
        bounded_bodies{c_}.bound_by_clause(sig, m, func_where(m, g.func));

        const auto returned{sig.signature_type(ret, m.src_of(g.func))};
        if (!returned || (*returned)->is_poison()) { return; }
        const auto said{[&](ip::index param) { return mentions(**returned, param); }};
        // With no defaults, only those before the first that the result doesn't say may be left out
        const auto lost{std::ranges::find_if_not(leading, said)};
        if (!this->leading(g).any_defaulted()) { leading.erase(lost, leading.end()); }
        shape.given = static_cast<usize>(std::ranges::count_if(leading, said));
        shape.type.emplace(**returned);
        shape.params = std::move(leading);
    });
    return shape;
}

auto comp::left_out::mentions(types::type& type, ip::index param) -> bool {
    // Read off itself, a type gives each parameter it has a place for
    result_shape                    alone{.type = {}, .params = {param}};
    found_t                         found(1);
    std::vector<const types::type*> open;
    DISCARD(read(type, type, alone, found, open));
    return found.front().has_value();
}

auto comp::left_out::solve(const unit&         user,
                           const result_shape& shape,
                           usize               unwraps,
                           types::type&        wanted,
                           const source&       src) -> std::vector<stdx::option<ip::index>> {
    found_t found(shape.params.size());
    bool    fits{true};
    bounded_bodies{c_}.with_stand_ins([&] {
        // What is unwrapped is wanted for its `Output`
        stdx::option<types::type&> pattern{*shape.type};
        analyzer                   at{c_, user};
        for (usize i{0}; i < unwraps && pattern; ++i) {
            const auto taken{analysis::unwrap{at}.output_of(*pattern, src)};
            pattern = taken ? *taken : stdx::none;
        }
        std::vector<const types::type*> open;
        fits = pattern && read(*pattern, wanted, shape, found, open);
    });
    return fits ? found : found_t(shape.params.size());
}

auto comp::left_out::read(types::type&                     pattern,
                          types::type&                     have,
                          const result_shape&              shape,
                          found_t&                         found,
                          std::vector<const types::type*>& open) -> bool {
    // A parameter written alone is the type there, whatever its place says of writing to it
    auto& value{*c_.ctx_.pool.value_type(pattern)};
    if (const auto at{std::ranges::find(shape.params, value.get_ip_index())};
        at != shape.params.end()) {
        const auto given{c_.ctx_.pool.value_type(have)->get_ip_index()};
        auto&      slot{found[static_cast<usize>(at - shape.params.begin())]};
        if (slot && *slot != given) { return false; }
        slot.emplace(given);
        return true;
    }
    if (pattern.get_kind() != have.get_kind()) {
        return !bounded_bodies{c_}.stand_in_within(pattern);
    }
    if (std::ranges::contains(open, &pattern)) { return true; }
    open.emplace_back(&pattern);
    const auto done{gsl::finally([&] { open.pop_back(); })};
    const auto inner{
        [&](types::type& p, types::type& h) { return read(p, h, shape, found, open); }};
    const auto length{[&](const types::element_count& p, const types::element_count& h) {
        for (usize i{0}; i < shape.params.size(); ++i) {
            const auto& known{c_.constants()};
            if (known.is_type(shape.params[i])) { continue; }
            auto& type{*known.value_at(shape.params[i]).type};
            if (types::is_integer(type.get_kind()) &&
                intern_length(c_.constants(), p, type) == shape.params[i]) {
                // One past what the parameter takes stays untyped, for its argument to report
                const auto known_length{h.known()};
                const bool fits{
                    !known_length ||
                    types::comptime_int_fits(big_int{u128{*known_length}}, type, c_.ptr_bits_)};
                auto& as{fits ? type
                              : c_.ctx_.get_builtin_resolved_type(types::type_kind::COMPTIME_INT)};
                return read_value(
                    shape.params[i], intern_length(c_.constants(), h, as), shape, found, open);
            }
        }
        return true;
    }};

    // Two instances of one constructor meet argument by argument
    const auto np{c_.nominal_of(pattern)};
    const auto nh{c_.nominal_of(have)};
    if (np && nh && np->creator && nh->creator) {
        const auto& cp{*np->creator};
        const auto& ch{*nh->creator};
        if (cp.owner != ch.owner || cp.decl != ch.decl ||
            cp.bindings.size() != ch.bindings.size()) {
            return false;
        }
        for (usize i{0}; i < cp.bindings.size(); ++i) {
            const auto& p{cp.bindings[i]};
            const auto& h{ch.bindings[i]};
            if (p.value && h.value) {
                if (!read_value(*p.value, *h.value, shape, found, open)) { return false; }
                continue;
            }
            if (p.pack_values.size() != h.pack_values.size()) { return false; }
            for (usize j{0}; j < p.pack_values.size(); ++j) {
                if (!read_value(p.pack_values[j], h.pack_values[j], shape, found, open)) {
                    return false;
                }
            }
        }
        return true;
    }

    const auto& p{pattern.get_data()};
    const auto& h{have.get_data()};
    if (const auto arr{p.as_opt<types::array>()}) {
        const auto& to{h.as<types::array>()};
        return length(arr->len, to.len) && inner(arr->underlying, to.underlying);
    }
    if (const auto vec{p.as_opt<types::vector>()}) {
        const auto& to{h.as<types::vector>()};
        return length(vec->len, to.len) && inner(vec->underlying, to.underlying);
    }
    if (const auto slice{p.as_opt<types::slice>()}) {
        return inner(slice->underlying, h.as<types::slice>().underlying);
    }
    if (const auto ptr{p.as_opt<types::pointer>()}) {
        return inner(ptr->underlying, h.as<types::pointer>().underlying);
    }
    if (const auto ref{p.as_opt<types::reference>()}) {
        return inner(ref->underlying, h.as<types::reference>().underlying);
    }
    if (const auto fn{p.as_opt<types::function>()}) {
        const auto& to{h.as<types::function>()};
        if (fn->params.size() != to.params.size()) { return false; }
        for (usize i{0}; i < fn->params.size(); ++i) {
            if (!inner(*fn->params[i], *to.params[i])) { return false; }
        }
        return inner(fn->return_type, to.return_type);
    }
    if (const auto from{types::tuple_of(pattern)}, to{types::tuple_of(have)}; from && to) {
        if (from->fields.size() != to->fields.size()) { return false; }
        for (usize i{0}; i < from->fields.size(); ++i) {
            if (!inner(from->type_at(i), to->type_at(i))) { return false; }
        }
    }
    return true;
}

auto comp::left_out::read_value(ip::index                        pattern,
                                ip::index                        have,
                                const result_shape&              shape,
                                found_t&                         found,
                                std::vector<const types::type*>& open) -> bool {
    auto& pool{c_.constants()};
    if (pool.is_type(pattern) != pool.is_type(have)) { return false; }
    if (pool.is_type(pattern)) {
        return read(pool.type_at(pattern), pool.type_at(have), shape, found, open);
    }
    const auto at{std::ranges::find(shape.params, pattern)};
    if (at == shape.params.end()) { return true; }
    auto& slot{found[static_cast<usize>(at - shape.params.begin())]};
    if (slot && *slot != have) { return false; }
    slot.emplace(have);
    return true;
}

} // namespace ghoti::sema::analysis
