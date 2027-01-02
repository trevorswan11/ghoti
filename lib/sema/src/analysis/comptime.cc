#include "sema/analysis/comptime.hh"
#include "default_args.hh"

#include <algorithm>
#include <bit>
#include <functional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "bounded_bodies.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "frames.hh"
#include "gir/instruction.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// The notes a diagnostic names its compile-time call stack with, past which they are counted
constexpr usize MAX_CALL_NOTES{8};

// Whether a value holds an address in an allocation `matches` picks
template <typename Match>
[[nodiscard]] auto any_memory(const ip::pool& pool, ip::index at, const Match& matches) -> bool {
    if (pool.is_type(at)) { return false; }
    const auto  holds{[&](ip::index e) { return any_memory(pool, e, matches); }};
    const auto& data{pool.value_at(at).data};
    if (const auto memory{data.as_opt<ip::memory_value>()}) { return matches(*memory); }
    if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        return std::ranges::any_of(agg->elements,
                                   [&](stdx::option<ip::index> e) { return e && holds(*e); });
    }

    if (const auto un{data.as_opt<ip::union_value>()}) {
        return std::ranges::any_of(un->payload, holds);
    }

    // A constant that is borrowed may itself hold an address
    if (const auto address{data.as_opt<ip::address_value>()}) {
        return std::ranges::any_of(address->pointee, holds);
    }

    if (const auto dyn{data.as_opt<ip::dyn_value>()}) { return dyn->object && holds(*dyn->object); }
    return false;
}

} // namespace

auto holds_memory(const ip::pool& pool, ip::index at) -> bool {
    return any_memory(pool, at, [](const ip::memory_value&) { return true; });
}

auto compilation::holds_memory_from(ip::index value, u32 base) -> bool {
    return any_memory(constants(), value, [&](const ip::memory_value& memory) {
        const auto alloc{alloc_of(memory)};
        return !alloc || (memory.alloc >= base && !alloc->lasting);
    });
}

auto compilation::over_unknown(const memo_key& call) -> bool {
    const auto unknown{[&](this const auto& self, ip::index arg) -> bool {
        if (constants().is_type(arg)) {
            return comp::bounded_bodies{*this}
                .stand_in_within(constants().type_at(arg))
                .has_value();
        }
        const auto& data{constants().value_at(arg).data};
        const auto  parts{data.as_opt<ip::aggregate_value>()};
        return data.is<ip::undefined_value>() ||
               (parts && std::ranges::any_of(parts->elements, [&](const auto& part) {
                    return part && self(*part);
                }));
    }};
    // A type parameter is bound in the instance, and its argument only holds the place
    return std::ranges::any_of(
               call.fn->bindings,
               [&](const auto& bound) { return bound.value && unknown(*bound.value); }) ||
           std::ranges::any_of(call.args, [&](ip::index arg) {
               if (constants().is_type(arg)) { return unknown(arg); }
               const auto type{constants().value_at(arg).type};
               return !(type && type->get_kind() == types::type_kind::TYPE) && unknown(arg);
           });
}

auto compilation::in_known_call() -> bool {
    return !calls_.empty() && !over_unknown(*calls_.back().key);
}

auto compilation::holds_heap_memory(ip::index value) -> bool {
    return any_memory(constants(), value, [&](const ip::memory_value& memory) {
        const auto alloc{alloc_of(memory)};
        return alloc && alloc->heap;
    });
}

auto memo_key_hash::operator()(const memo_key& key) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(std::bit_cast<uptr>(key.fn))};
    for (const auto arg : key.args) { h.combine(std::to_underlying(arg)); }
    return h.finalize();
}

auto compilation::call_comptime(const unit&            caller,
                                const source&          src,
                                instance&              fn,
                                std::vector<ip::index> args) -> result<operand> {
    PROFILE_FUNCTION();
    // An edit to this body now changes what its callers computed
    const auto name{fn.owner->uir->string(fn.owner->uir->decl_at(fn.decl).name)};
    comptime_read_[fn.owner->source.get()].emplace(name);
    memo_key key{.fn = &fn, .args = std::move(args)};

    // A failed call given a value a check leaves unknown has a result the check doesn't know either
    const auto unknown_result{[&](const std::vector<ip::index>& given) -> result<operand> {
        const auto kind{fn.return_type->get_kind()};
        const bool typed{types::is_value_type(kind) || types::is_comptime_numeric(kind)};
        if (!checking_bounds() || (!typed && kind != types::type_kind::TYPE) ||
            std::ranges::none_of(given, [&](ip::index arg) {
                return known_is<ip::undefined_value>(constants(), arg);
            })) {
            return stdx::err{stop::POISON};
        }
        return operand{comp::bounded_bodies{*this}.unknown_of(*fn.return_type)};
    }};

    // A call given compile-time memory may read what was stored there since, or resume a frame
    const bool borrows{std::ranges::any_of(key.args, [&](ip::index arg) {
        return holds_memory(constants(), arg) || comp::frames{*this}.holds_comptime_frame(arg);
    })};
    if (const auto found{memo_.find(key)}; !borrows && found != memo_.end()) {
        const auto& memo{found->second};
        if (!memo.value) { return unknown_result(key.args); }
        if (memo.differs_at_runtime) {
            if (folds_for_runtime_) { return needs_runtime(caller, src); }
            note_differs_at_runtime();
        }
        return *memo.value;
    }

    if (calls_.size() >= limits_.recursion) {
        return report(caller,
                      src,
                      sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                      "Compile-time function recursion limit exceeded");
    }

    // One already running on the same arguments, whose memory nothing changed, runs the same way
    const bool endless{!borrows && std::ranges::any_of(calls_, [&](const comptime_frame& frame) {
        return !frame.impure && *frame.key == key;
    }) && !(checking_bounds() && over_unknown(key))};
    if (endless) {
        return report(caller,
                      src,
                      sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                      fmt::format("Compile-time function recursion never ends, as '{}' calls "
                                  "itself with the same arguments",
                                  name));
    }

    calls_.emplace_back<comptime_frame>({
        .caller     = &caller,
        .call_src   = src,
        .key        = &key,
        .alloc_base = alloc_count(),
    });
    const auto saved{limits_};
    auto       value{[&] {
        analyzer a{*this, *fn.owner, fn};
        return a.eval_call(key.args);
    }()};
    limits_ = saved;
    const bool impure{calls_.back().impure};
    const bool differs_at_runtime{calls_.back().differs_at_runtime};
    calls_.pop_back();

    // Two equal calls returning heap memory each have their own block
    const auto returned{value ? value->as_opt<ip::index>() : stdx::none};
    const bool holds_heap{returned && (holds_heap_memory(*returned) ||
                                       comp::frames{*this}.holds_comptime_frame(*returned))};

    const bool failed{!value && value.error() == stop::POISON};
    auto       settled{failed ? unknown_result(key.args) : value};

    // What a check couldn't tell of values that it knows is worked out by the next use after it
    const bool unknown{
        checking_bounds() && !over_unknown(key) &&
        (failed || (returned && known_is<ip::undefined_value>(constants(), *returned)))};
    // A call that needed a runtime value or stopped early is retried by its next use
    if (!impure && !borrows && !holds_heap && !unknown &&
        (value || value.error() == stop::POISON)) {
        memo_.emplace(std::move(key),
                      memo_entry{.value = value ? stdx::option<operand>{*value} : stdx::none,
                                 .differs_at_runtime = differs_at_runtime});
    }

    return settled;
}

auto compilation::new_alloc(const comptime_alloc& alloc) -> comptime_place {
    auto& made{allocs_.emplace_back(alloc)};
    made.serial = next_alloc_++;
    made.owner  = running_frame_;
    return comptime_place{static_cast<u32>(allocs_.size() - 1)};
}

auto compilation::release_allocs(u32 base) -> void {
    // A lasting one keeps its index, and another frame's evaluation ends its own
    for (auto& alloc : allocs_ | std::views::drop(base)) {
        if (!alloc.lasting && alloc.owner == running_frame_) {
            alloc = comptime_alloc{.type                = stdx::none,
                                   .contents            = {},
                                   .frame               = 0,
                                   .runtime_depth       = 0,
                                   .keeps_comptime_type = false,
                                   .serial              = ENDED_ALLOC};
        }
    }
    while (allocs_.size() > base && allocs_.back().serial == ENDED_ALLOC) { allocs_.pop_back(); }
}

auto compilation::note_read(const comptime_place& p) -> void {
    const auto& alloc{allocs_[p.alloc]};
    if (!alloc.lasting) { return; }
    for (auto& frame : calls_) {
        if (!alloc.heap || p.alloc < frame.alloc_base) { frame.impure = true; }
    }
}

auto compilation::note_store(const comptime_place& p) -> void {
    // A module-level `comptime let mut` outlives every call, however late it was made
    const bool lasting{allocs_[p.alloc].lasting && !allocs_[p.alloc].heap};
    for (auto& frame : calls_) {
        if (lasting || p.alloc < frame.alloc_base) { frame.impure = true; }
    }
}

compilation::speculation::speculation(compilation& comp) noexcept
    : diagnostics{comp.diagnostics_.size()}, reports{comp.reports_}, logs{comp.logs_.size()},
      memo{comp.memo_.size()}, failed_decls{comp.failed_decls_.size()},
      failed_types{comp.failed_types_.size()}, broken_impls{comp.broken_order_.size()},
      failed_checks{comp.failed_checks_.size()}, runtime_site{comp.runtime_site_.has_value()},
      step_limit_reported{comp.step_limit_reported_},
      outer_allocs{std::exchange(comp.speculation_allocs_, comp.alloc_count())}, owner{comp} {
    ++comp.speculating_;
}

compilation::speculation::~speculation() {
    owner.speculation_allocs_ = outer_allocs;
    if (--owner.speculating_ > 0) { return; }
    owner.failed_decls_.clear();
    owner.failed_types_.clear();
}

auto compilation::speculate() -> speculation { return speculation{*this}; }

auto compilation::enter_return_type(const instance_key& key, const unit& u, const source& src)
    -> result<void> {
    if (std::ranges::contains(return_types_, key)) {
        return report(u,
                      src,
                      sema::error::CYCLIC_DEPENDENCY,
                      fmt::format("the return type of '{0}' calls the same instance of '{0}', "
                                  "so it depends on itself",
                                  key.fn->name));
    }
    if (return_types_.size() >= limits_.recursion) {
        return report(u,
                      src,
                      sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                      fmt::format("'{}' recursed past the limit while reading its return type",
                                  key.fn->name));
    }
    return_types_.emplace_back(key);
    return {};
}

namespace {

// Whether `code` is about a value that only code that runs computes
[[nodiscard]] auto is_value_error(sema::error code) -> bool {
    return code == sema::error::COMPTIME_EVALUATION_FAILED ||
           code == sema::error::LITERAL_OUT_OF_RANGE;
}

} // namespace

auto compilation::keeps_error_since(const report_mark& from) const -> bool {
    for (usize i{from.diagnostics}; i < diagnostics_.size(); ++i) {
        if (!is_value_error(diagnostics_[i].get_error())) { return true; }
    }
    return false;
}

auto compilation::drop_value_errors(const report_mark& from) -> bool {
    const auto rest{diagnostics_.split_off(from.diagnostics)};
    bool       dropped{false};
    for (const auto& d : rest) {
        if (!is_value_error(d.get_error())) {
            diagnostics_.push_back(d);
        } else {
            dropped = true;
        }
    }
    if (!dropped) { return false; }

    // With nothing else wrong the code around the arm is checked as if it had reported nothing
    if (diagnostics_.size() == from.diagnostics) { reports_ = from.reports; }
    // Passing the step limit is one of them, which the next evaluation reports
    step_limit_reported_ = from.step_limit_reported;
    return true;
}

auto compilation::errors_since(const speculation& s) const -> std::vector<sema::error> {
    std::vector<sema::error> codes;
    for (usize i{s.diagnostics}; i < diagnostics_.size(); ++i) {
        codes.emplace_back(diagnostics_[i].get_error());
    }
    return codes;
}

auto compilation::take_compile_error(const speculation& s) -> stdx::option<std::string> {
    if (diagnostics_.size() != s.diagnostics + 1 ||
        diagnostics_[s.diagnostics].get_error() != sema::error::COMPILE_ERROR_REACHED) {
        return stdx::none;
    }
    // It starts with the name of the function it is in, which isn't one the caller called
    std::string text{*diagnostics_[s.diagnostics].get_message()};
    // What is said again without it has none to take off
    text.erase(0, std::exchange(compile_error_prefix_, 0));
    abandon(s);
    --compile_errors_reached_;
    return text;
}

auto compilation::note_probe_write(u32 alloc) -> void {
    for (auto& probe : probes_) {
        const bool kept{std::ranges::contains(
            probe.written, alloc, [](const auto& saved) { return saved.first; })};
        if (alloc < probe.allocs && !kept) { probe.written.emplace_back(alloc, allocs_[alloc]); }
    }
}

auto compilation::analyze_probed_bodies() -> void {
    // A body may start a probe of its own, so the innermost is found again each time
    const auto depth{probes_.size() - 1};
    while (probes_[depth].taken < probes_[depth].reached.size() && !cancelled()) {
        auto& fn{*probes_[depth].reached[probes_[depth].taken++]};
        if (body_analyzed(fn)) { continue; }
        const auto& d{fn.owner->uir->decl_at(fn.decl)};
        if (d.node) {
            const auto settled{settle_comptime_only(fn, *fn.owner, source{*d.node})};
            if (!settled || *settled) { continue; }
        }
        DISCARD(analyze_body(fn));
    }
}

auto compilation::begin_probe() -> void {
    probes_.emplace_back(probe{.allocs  = alloc_count(),
                               .globals = gir_.get_globals().size(),
                               .vtables = comp::dyn{*this}.root_source().dyn_vtables.size()});
}

auto compilation::end_probe() -> void {
    auto ended{std::move(probes_.back())};
    probes_.pop_back();
    // What it made stays in the program, with functions only the block analyzed
    const auto& globals{gir_.get_globals()};
    for (usize i{ended.globals}; i < globals.size(); ++i) {
        probe_made_.insert(lasting_name(globals[i]->name));
    }
    const auto& vtables{comp::dyn{*this}.root_source().dyn_vtables};
    for (usize i{ended.vtables}; i < vtables.size(); ++i) {
        probe_made_.insert(lasting_name(vtables[i].symbol));
    }
    for (const auto fn : ended.reached) { probe_reached_.try_emplace(std::string{fn->symbol}, fn); }
    for (const auto fn : ended.analyzed) {
        fn->analyzed = false;
        analyzed_sealed_.erase(fn);
    }
    for (auto& [alloc, before] : ended.written) { allocs_[alloc] = std::move(before); }
    for (const auto n : ended.failed_types) {
        if (n->state == nominal_state::FAILED) { n->state = nominal_state::DECLARED; }
    }
}

auto compilation::reported_at(const unit&      u,
                              const source&    src,
                              sema::error      code,
                              std::string_view unless_noted) const -> bool {
    const auto span{span_of(u, src)};
    return std::ranges::any_of(diagnostics_, [&](const sema::diagnostic& seen) {
        return seen.get_error() == code && seen.get_span() == span &&
               seen.origin().get() == u.source.get() &&
               std::ranges::none_of(seen.get_notes(), [&](const diagnostic_note& note) {
                   return note.text == unless_noted;
               });
    });
}

auto compilation::abandon(const speculation& s) -> void {
    DISCARD(diagnostics_.split_off(s.diagnostics));
    reports_             = s.reports;
    step_limit_reported_ = s.step_limit_reported;
    DISCARD(logs_.split_off(s.logs));

    // A call that failed here lost its error with the diagnostics, so its next use runs it again
    std::vector<memo_key> failed;
    for (usize i{s.memo}; i < memo_.values().size(); ++i) {
        if (!memo_.values()[i].second.value) { failed.emplace_back(memo_.values()[i].first); }
    }
    for (const auto& key : failed) { memo_.erase(key); }

    // So did a declaration that failed here
    for (usize i{s.failed_decls}; i < failed_decls_.size(); ++i) {
        auto& state{failed_decls_[i]()};
        if (state.status == decl_status::FAILED) { state.status = decl_status::UNRESOLVED; }
    }
    failed_decls_.resize(std::min(failed_decls_.size(), s.failed_decls));
    while (failed_types_.size() > s.failed_types) {
        auto& n{*failed_types_.back()};
        if (n.state == nominal_state::FAILED) { n.state = nominal_state::DECLARED; }
        failed_types_.pop_back();
    }

    // And an impl found broken here, whose error went with them, so its next match reports it
    for (usize i{s.broken_impls}; i < broken_order_.size(); ++i) {
        broken_impls_.erase(broken_order_[i]);
    }
    broken_order_.erase(broken_order_.begin() +
                            static_cast<isize>(std::min(broken_order_.size(), s.broken_impls)),
                        broken_order_.end());

    // And a type's impls checked here, which its next lookup checks again
    while (failed_checks_.size() > s.failed_checks) {
        checked_impls_.erase(failed_checks_.back());
        dropped_checks_.insert(failed_checks_.back());
        failed_checks_.pop_back();
    }
    if (!s.runtime_site) { runtime_site_.reset(); }
}

auto compilation::bool_ops_starting_at(const unit& u, inst_id inst) -> gsl::span<const inst_id> {
    if (bool_starts_.size() <= u.index) { bool_starts_.resize(u.index + 1); }
    auto& starts{bool_starts_[u.index]};
    if (!starts) {
        auto&       built{starts.emplace()};
        const auto& m{*u.uir};
        for (u32 i{0}; i < m.instruction_count(); ++i) {
            const inst_id at{i};
            const auto    t{m.tag_of(at)};
            if (t != tag::bool_and && t != tag::bool_or) { continue; }
            record_reader rec{m, m.data_of(at).pl.extra};
            rec.skip_ref().skip_body();
            if (const auto start{rec.inst_field()}) { built[*start].emplace_back(at); }
        }

        // An enclosing `and` / `or` is lowered after the ones its left side holds
        for (auto& [start, ops] : built) { std::ranges::sort(ops, std::ranges::greater{}); }
    }

    const auto found{starts->find(inst)};
    if (found == starts->end()) { return {}; }
    return found->second;
}

auto compilation::needs_runtime(const unit& u, const source& src) -> stdx::err<stop> {
    if (runtime_site_) { return stdx::err{stop::RUNTIME}; }
    runtime_site_.emplace(&u, src);
    // A need inside std is the program's call into std to answer for
    if (is_library_unit(u)) {
        for (const auto& frame : calls_ | std::views::reverse) {
            if (is_library_unit(*frame.caller)) { continue; }
            runtime_site_->entry.emplace(frame.caller, frame.call_src);
            break;
        }
    }
    return stdx::err{stop::RUNTIME};
}

auto compilation::is_library_unit(const unit& u) const -> bool {
    if (is_prelude_source(u)) { return true; }
    const auto std_mod{ctx_.modules.find_loaded_library_module("std")};
    if (!std_mod) { return false; }
    const auto rel{u.source->path.lexically_relative(std_mod->path.parent_path())};
    return !rel.empty() && *rel.begin() != "..";
}

auto compilation::note_runtime_let(const unit& u, std::string_view name, const source& init)
    -> void {
    if (!runtime_site_ || runtime_site_->through_let) { return; }
    runtime_site_->through_let.emplace(
        fmt::format("'{}' could not be evaluated at compile time", name),
        located_span{u.source->path, span_of(u, init)});
}

namespace {

auto origin_key(const unit& u, decl_id decl) -> u64 {
    return (static_cast<u64>(u.index) << 32U) | static_cast<u32>(decl);
}

} // namespace

auto compilation::note_break_origin(const unit& u, decl_id decl, diagnostic_note note) -> void {
    break_origins_.insert_or_assign(origin_key(u, decl), std::move(note));
}

auto compilation::break_origin(const unit& u, decl_id decl) const -> stdx::option<diagnostic_note> {
    const auto found{break_origins_.find(origin_key(u, decl))};
    if (found == break_origins_.end()) { return stdx::none; }
    return found->second;
}

auto compilation::report_runtime_need(const unit&                 u,
                                      const stdx::option<source>& at,
                                      sema::error                 code,
                                      std::string                 message) -> stdx::err<stop> {
    auto site{std::exchange(runtime_site_, stdx::none)};
    // The program's call into std is reported, noting what in std needed runtime
    if (site && site->entry) {
        const auto& [entry_unit, entry_src]{*site->entry};
        return report(*entry_unit,
                      entry_src,
                      code,
                      "This call can't run at compile time, since it reaches what only runtime "
                      "code can do, like I/O",
                      located_note(*site->u, site->src, "only runtime code can do this"));
    }
    const auto note{site ? site->through_let : stdx::option<diagnostic_note>{}};
    if (at) { return report(u, *at, code, std::move(message), note); }
    if (site) { return report(*site->u, site->src, code, std::move(message), note); }
    return stdx::err{stop::POISON};
}

auto compilation::add_call_notes(sema::diagnostic& d) const -> void {
    // The compile-time calls come first, innermost first, then the calls that made the instances
    std::vector<std::pair<std::string, located_span>> notes;
    for (const auto& frame : calls_ | std::views::reverse) {
        notes.emplace_back(
            fmt::format("in the compile-time call to '{}'", qualified_name(*frame.key->fn)),
            located_span{frame.caller->source->path, span_of(*frame.caller, frame.call_src)});
    }

    auto body{bodies_.empty() ? stdx::option<const instance&>{} : *bodies_.back()};
    for (usize hops{0}; body && body->asked_by() && hops <= MAX_CALL_NOTES; ++hops) {
        const auto& use{*body->asked_by()};
        // A default helper is no function anyone wrote, and its caller is the next one out
        if (is_default_helper(*body)) {
            body = use.by;
            continue;
        }
        notes.emplace_back(
            fmt::format("in the instance of '{}' called here", qualified_name(*body)),
            located_span{use.u->source->path, span_of(*use.u, use.src)});
        body = use.by;
    }

    for (usize i{0}; i < notes.size(); ++i) {
        if (i == MAX_CALL_NOTES) {
            d.with_note(fmt::format("... {} more", notes.size() - MAX_CALL_NOTES));
            return;
        }
        d.with_note(std::move(notes[i].first), std::move(notes[i].second));
    }
}

analyzer::analyzer(compilation& comp, const unit& u, instance& fn) noexcept
    : comp_{comp}, u_{u}, fn_{fn}, captures_{fn.captures}, pack_captures_{fn.pack_captures},
      scope_{fn.scope}, self_type_{fn.self_type}, impl_{fn.impl}, bounds_{fn.bounds},
      frame_{comp.next_frame()}, alloc_base_{comp.alloc_count()} {
    env_values_ = fn.comptime_env;
    env_frame_  = fn.env_frame;
}

auto analyzer::eval_call(gsl::span<const ip::index> args) -> result<operand> {
    PROFILE_FUNCTION();
    record_reader rec{record(fn_->func)};
    const auto    params{params_of(mod(), rec.body_field())};
    rec.skip_body();
    const auto body{rec.body_field()};
    usize      arg{0};
    for (usize i{0}; const auto param : params) {
        if (fn_->fills && i >= fn_->fills->given) { break; }
        const auto binding{fn_->bindings.empty() ? stdx::option<param_binding>{}
                                                 : stdx::option<param_binding>{fn_->bindings[i]}};
        ++i;
        if (binding && binding->value) {
            values_.insert_or_assign(param, operand{*binding->value});
            if (binding->has_slot) { ++arg; }
            continue;
        }

        if (binding && binding->pack_size && !binding->has_slot) {
            bind_comptime_pack(param, binding->pack_values);
            continue;
        }

        // A pack takes one argument per value it holds
        if (binding && binding->pack_size) {
            std::vector<operand> elements;
            for (usize k{0}; k < *binding->pack_size; ++k) {
                elements.emplace_back(TRY(drops{*this}.own_known(operand{args[arg++]})));
            }
            values_.insert_or_assign(param, pack_ref{static_cast<u32>(packs_.size())});
            packs_.emplace_back(std::move(elements));
            continue;
        }

        // A parameter the body writes lives in compile-time memory
        record_reader p{record(param)};
        p.skip_str().skip_body().skip_body();
        const bool written{(p.u32_field() & flags::PARAM_WRITTEN) != 0};
        const bool dropped{!comp_.constants().is_type(args[arg]) &&
                           TRY(drops{*this}.needed(type_of(operand{args[arg]})))};
        if (written || dropped) {
            const auto index{args[arg++]};
            auto&      type{type_of(operand{index})};
            values_.insert_or_assign(param,
                                     operand{comp_.new_alloc({
                                         .type                = type,
                                         .contents            = {.whole = index, .parts = {}},
                                         .frame               = frame_,
                                         .runtime_depth       = absolute_runtime_depth(),
                                         .keeps_comptime_type = false,
                                     })});
            continue;
        }

        values_.insert_or_assign(param, operand{args[arg++]});
    }
    if (comp::entry{comp_}.tracks_caller(*fn_) && arg < args.size()) {
        caller_location_.emplace(args[arg]);
    }
    if (fn_->fills) {
        TRY(default_args{*this}.run_helper());
        return *jump_->value;
    }

    // A call that ran at compile time followed one path, and the checks cover the rest
    if (auto ran{analyze_body(body)}; !ran) {
        return stdx::err{explain_failed_eval(body, ran.error())};
    }
    // What a cancelled wait gives is never used, as the code after it didn't run
    if (!frame_cancelled_) { check_definedness(body, true); }
    if (jump_ && jump_->what == jump::kind::RETURN) { return *jump_->value; }
    // A frame's body ends by running out, which its frame turns into what it hands back
    if (fn_->return_type->get_kind() == types::type_kind::VOID_ || frame_body_) {
        return void_value();
    }
    return comp_.report(u_,
                        src_of(fn_->func),
                        sema::error::RETURN_TYPE_MISMATCH,
                        fmt::format("Function returning '{}' never returns a value",
                                    comp_.ctx().type_display_name(*fn_->return_type)));
}

auto analyzer::require_comptime(const operand& op, const source& src) -> result<ip::index> {
    if (const auto index{comptime_value(op)}) { return *index; }
    // A function's compile-time value is its symbol, which it is called and exported by
    if (const auto fn{op.as_opt<function_ref>()}) { return comp_.function_value(*fn->fn); }

    return comp_.needs_runtime(u_, src);
}

auto analyzer::reject_escaping_memory(ip::index value, const source& src) -> result<void> {
    if (!comp_.holds_memory_from(value, alloc_base_)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ESCAPING_LOCAL_REFERENCE,
                        "This value refers to a compile-time local, which ends with the evaluation "
                        "that made it; return a copy instead, such as an array, or allocate it "
                        "with `std.heap.comptime_allocator`");
}

auto analyzer::require_comptime_int(const operand& op, const source& src) -> result<big_int> {
    const auto index{TRY(require_comptime(op, src))};
    if (const auto number{int_of(comp_.constants(), index)}) { return *number; }
    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        fmt::format("'{}' must be a known integer, not undefined",
                                    comp_.ctx().type_display_name(type_of(op))));
}

auto analyzer::at_comptime_boundary(result<operand> value, const source& src) -> result<operand> {
    // A `@skip` the evaluation ran skips the test here
    if (!value && value.error() == stop::SKIP) {
        auto&      ctx{comp_.ctx()};
        auto&      text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
        const auto message{comp_.constants().intern(comp_.take_skip(), text_type)};
        if (!gir_fn_) {
            return comp_.report(u_,
                                src,
                                sema::error::TEST_BUILTIN_OUTSIDE_TEST,
                                "'@skip' may only be used inside a 'test' block or a `@[testing]` "
                                "function");
        }
        return entry{*this}.emit_skip(constant(message, text_type), src);
    }

    if (value || value.error() != stop::RUNTIME) { return value; }
    return comp_.report_runtime_need(u_,
                                     stdx::none,
                                     sema::error::COMPTIME_EVALUATION_FAILED,
                                     "unable to evaluate at compile time");
}

namespace {

// The operands an instruction reads, for the instructions a comptime read may run again
[[nodiscard]] auto reevaluable_operands(const module_t& m, inst_id inst)
    -> stdx::option<std::vector<ref>> {
    const auto& d{m.data_of(inst)};
    switch (m.tag_of(inst)) {
    case tag::add:
    case tag::sub:
    case tag::mul:
    case tag::div:
    case tag::mod:
    case tag::add_wrap:
    case tag::sub_wrap:
    case tag::mul_wrap:
    case tag::add_sat:
    case tag::sub_sat:
    case tag::mul_sat:
    case tag::shl_sat:
    case tag::shl_wrap:
    case tag::shl:
    case tag::shr:
    case tag::bit_and:
    case tag::bit_or:
    case tag::bit_xor:
    case tag::cmp_eq:
    case tag::cmp_ne:
    case tag::cmp_lt:
    case tag::cmp_le:
    case tag::cmp_gt:
    case tag::cmp_ge:       return std::vector{d.bin.lhs, d.bin.rhs};
    case tag::neg:
    case tag::neg_wrap:
    case tag::pos:
    case tag::int_only:
    case tag::bool_not:
    case tag::negated_type:
    case tag::bit_not:      return std::vector{d.un.operand};
    case tag::let_value:    {
        record_reader rec{m, d.pl.extra};
        rec.skip_str().skip_ref();
        return std::vector{*rec.ref_field()};
    }
    case tag::call: {
        record_reader rec{m, d.pl.extra};
        std::vector   refs{*rec.ref_field()};
        if (rec.ref_field()) { return stdx::none; }
        for (const auto arg : rec.refs_field()) { refs.emplace_back(arg); }
        return refs;
    }
    case tag::field_call: {
        record_reader rec{m, d.pl.extra};
        std::vector   refs{*rec.ref_field()};
        rec.skip_str().skip_u32();
        if (rec.ref_field()) { return stdx::none; }
        for (const auto arg : rec.refs_field()) { refs.emplace_back(arg); }
        return refs;
    }
    case tag::elem_val:   return std::vector{d.bin.lhs, d.bin.rhs};
    case tag::load:       return std::vector{d.un.operand};

    // An address is taken again of what its operand is at compile time
    case tag::ref_of:
    case tag::address_of: {
        record_reader rec{m, d.pl.extra};
        return std::vector{*rec.ref_field()};
    }

    // A closure is built again from what it captures
    case tag::closure: {
        record_reader rec{m, d.pl.extra};
        rec.skip_ref();
        const auto       count{rec.count()};
        std::vector<ref> refs;
        for (u32 i{0}; i < count; ++i) {
            refs.emplace_back(*rec.ref_field());
            rec.skip_u32().skip_str();
        }

        return refs;
    }

    // A cast computes nothing but its value
    case tag::builtin: {
        record_reader rec{m, d.pl.extra};
        switch (static_cast<syntax::builtin_t>(rec.u32_field())) {
        case syntax::builtin_t::INT_CAST:
        case syntax::builtin_t::TRUNCATE:
        case syntax::builtin_t::BIT_CAST:
        case syntax::builtin_t::INT_FROM_BOOL:
        case syntax::builtin_t::BOOL_FROM_INT:
        case syntax::builtin_t::FROM_BACKING_INT:
        case syntax::builtin_t::BACKING_INT:
        case syntax::builtin_t::INT_FROM_FLOAT:
        case syntax::builtin_t::FLOAT_FROM_INT:
        case syntax::builtin_t::FLOAT_CAST:
        case syntax::builtin_t::AS:               {
            const auto args{rec.refs_field()};
            return std::vector<ref>{args.begin(), args.end()};
        }
        default: return stdx::none;
        }
    }
    case tag::elem_ptr: {
        record_reader rec{m, d.pl.extra};
        const auto    object{*rec.ref_field()};
        return std::vector{object, *rec.ref_field()};
    }
    case tag::field_ptr: {
        record_reader rec{m, d.pl.extra};
        return std::vector{*rec.ref_field()};
    }
    case tag::slice: {
        record_reader    rec{m, d.pl.extra};
        std::vector<ref> refs{*rec.ref_field()};
        for (const auto bound : {rec.ref_field(), rec.ref_field()}) {
            if (bound) { refs.emplace_back(*bound); }
        }

        return refs;
    }

    // The right side's body runs again at compile time with the rest of the instruction
    case tag::bool_and:
    case tag::bool_or:  {
        record_reader rec{m, d.pl.extra};
        return std::vector{*rec.ref_field()};
    }
    case tag::field_val: {
        record_reader rec{m, d.pl.extra};
        return std::vector{*rec.ref_field()};
    }
    case tag::with_init: {
        record_reader    rec{m, d.pl.extra};
        std::vector<ref> refs{*rec.ref_field()};
        const auto       count{rec.count()};
        for (u32 i{0}; i < count; ++i) {
            rec.skip_str();
            refs.emplace_back(*rec.ref_field());
        }

        return refs;
    }
    case tag::init_struct: {
        record_reader    rec{m, d.pl.extra};
        std::vector<ref> refs;
        rec.skip_ref();
        const auto count{rec.count()};
        for (u32 i{0}; i < count; ++i) {
            rec.skip_str();
            refs.emplace_back(*rec.ref_field());
        }

        return refs;
    }
    case tag::init_array: {
        record_reader rec{m, d.pl.extra};
        rec.skip_ref();
        const auto values{rec.refs_field()};
        return std::vector<ref>{values.begin(), values.end()};
    }
    case tag::array_lit: {
        record_reader rec{m, d.pl.extra};
        rec.skip_ref().skip_ref().skip_u32();
        const auto items{rec.refs_field()};
        return std::vector<ref>{items.begin(), items.end()};
    }
    default: return stdx::none;
    }
}

} // namespace

auto analyzer::operands_known(inst_id inst) const -> bool {
    const auto operands{reevaluable_operands(mod(), inst)};
    if (!operands) { return false; }
    return std::ranges::all_of(*operands, [&](ref r) {
        const auto operand_inst{as_inst(r)};
        if (!operand_inst || mod().tag_of(*operand_inst) == tag::str) { return true; }
        const auto found{values_.find(*operand_inst)};
        if (found == values_.end()) { return false; }
        const auto& op{found->second};
        if (comptime_value(op) || op.is<global_const>() || op.is<function_ref>() ||
            op.is<generic_ref>() || op.is<module_ref>() || op.is<enum_literal>()) {
            return true;
        }

        // A vector built at runtime from a known value
        if (op.is<gir::value>() && built_value(op)) { return true; }

        // An immutable binding of a known value
        if (const auto bound{op.as_opt<slot_value>()};
            bound && !bound->is_mutable && bound->known) {
            return true;
        }

        // An immutable member of a module or type, like `builtin.cpu`, is a constant too
        const auto slot{op.as_opt<place>()};
        if (!slot || slot->is_mutable || mod().tag_of(*operand_inst) != tag::field_ptr) {
            return false;
        }

        record_reader rec{mod(), mod().data_of(*operand_inst).pl.extra};
        const auto    owner{as_inst(*rec.ref_field())};
        if (!owner) { return true; }
        const auto held{values_.find(*owner)};
        if (held == values_.end()) { return false; }
        const auto index{comptime_value(held->second)};
        const auto bound{held->second.as_opt<slot_value>()};
        return held->second.is<module_ref>() || (index && comp_.constants().is_type(*index)) ||
               (bound && bound->global_value);
    });
}

auto analyzer::reaches_call(ref r) const -> bool {
    const auto inst{as_inst(r)};
    if (!inst || !values_.contains(*inst)) { return false; }
    const auto t{mod().tag_of(*inst)};
    if (t == tag::call || t == tag::field_call || operator_calls_.contains(*inst)) { return true; }
    // An address is only compared where the program runs
    if (t == tag::ref_of || t == tag::address_of) { return true; }

    // An address's number is only known at runtime
    if (t == tag::builtin) {
        record_reader rec{record(*inst)};
        if (static_cast<syntax::builtin_t>(rec.u32_field()) == syntax::builtin_t::INT_FROM_PTR) {
            return true;
        }
    }
    const auto operands{reevaluable_operands(mod(), *inst)};
    return operands && std::ranges::any_of(*operands, [&](ref o) { return reaches_call(o); });
}

auto analyzer::reevaluating_address() const -> bool {
    for (const auto outer : reevaluating_ | std::views::reverse) {
        const auto t{mod().tag_of(outer)};
        if (t == tag::ref_of || t == tag::address_of) { return true; }
        if (t != tag::field_ptr && t != tag::elem_ptr) { return false; }
    }
    return false;
}

auto analyzer::reevaluate(ref r, const source& src) -> result<operand> {
    const auto inst{as_inst(r)};
    if (!inst) { return resolve(r, src); }
    const auto found{values_.find(*inst)};
    if (found == values_.end()) { return resolve(r, src); }

    // An aggregate global is its value at compile time
    if (const auto g{found->second.as_opt<global_const>()}) { return g->value; }
    if (const auto s{found->second.as_opt<slot_value>()}; s && s->known) { return *s->known; }
    // A vector built at runtime is known at compile time
    if (found->second.is<gir::value>()) {
        if (const auto built{built_value(found->second)}) { return operand{*built}; }
    }

    // A `let mut` global whose address is taken is named again, as the address is known
    const auto t{mod().tag_of(*inst)};
    if (t == tag::decl_ref && found->second.is<place>() && reevaluating_address()) {
        const auto scope{comptime_scope()};
        return analyze_inst(*inst);
    }

    // A field or element address is computed again on its object's compile-time value
    const bool address{found->second.is<place>() && (t == tag::field_ptr || t == tag::elem_ptr)};
    if (!found->second.is<gir::value>() && !found->second.is<merge_ref>() &&
        !found->second.is<slot_value>() && !address) {
        return found->second;
    }

    const auto& inst_src{src_of(*inst)};
    const auto  operands{reevaluable_operands(mod(), *inst)};
    if (!operands) { return comp_.needs_runtime(u_, inst_src); }

    // A value that depends on itself, like a closure capturing its own `let`, has no known value
    if (std::ranges::contains(reevaluating_, *inst)) { return comp_.needs_runtime(u_, inst_src); }
    reevaluating_.emplace_back(*inst);
    const auto leave{gsl::finally([&] { reevaluating_.pop_back(); })};

    // Each runtime operand is run again first, then this instruction on their comptime values
    std::vector<std::pair<inst_id, operand>> saved;
    const auto                               restore{gsl::finally([&] {
        for (auto& [i, value] : saved) { values_.insert_or_assign(i, std::move(value)); }
    })};
    for (const auto operand_ref : *operands) {
        const auto operand_inst{as_inst(operand_ref)};
        if (!operand_inst || !values_.contains(*operand_inst)) { continue; }
        auto value{reevaluate(operand_ref, inst_src)};
        if (!value) {
            if (value.error() == stop::RUNTIME && mod().tag_of(*inst) == tag::let_value) {
                record_reader rec{record(*inst)};
                comp_.note_runtime_let(u_, rec.str_field(), src_of(*operand_inst));
            }

            return stdx::err{value.error()};
        }

        saved.emplace_back(*operand_inst, values_.at(*operand_inst));
        values_.insert_or_assign(*operand_inst, std::move(*value));
    }

    const auto scope{comptime_scope()};
    return analyze_inst(*inst);
}

} // namespace ghoti::sema::analysis
