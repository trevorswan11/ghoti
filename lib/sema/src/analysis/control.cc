#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "conformance.hh"
#include "drops.hh"
#include "generators.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "gir/segment.hh"
#include "markers.hh"
#include "module/sema/error.hh"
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
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

// What a loop unwrapping its condition binds, from a `while` or a `for (s) |x| .await`
struct loop_captures {
    stdx::option<ast::capture_t> payload_capture;
    stdx::option<ast::capture_t> else_capture;
};

[[nodiscard]] auto captures_of(const ast::AST& tree, ast::node_id node) -> loop_captures {
    if (const auto loop{tree.get_as_opt<ast::for_loop_expr>(node)}) {
        return {.payload_capture = loop->captures.front(), .else_capture = stdx::none};
    }
    const auto& loop{tree.get_as<ast::while_loop_expr>(node)};
    return {.payload_capture = loop.payload_capture, .else_capture = loop.else_capture};
}

} // namespace

auto analyzer::void_value() -> operand {
    return comp_.constants().intern(ip::void_value{}, builtin(types::type_kind::VOID_));
}

auto analyzer::condition(const operand& op, const source& src) -> result<gir::value> {
    auto& type{type_of(op)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    // A pointer holds when it isn't null
    if (type.get_kind() == types::type_kind::POINTER) {
        auto&      bool_type{builtin(types::type_kind::BOOL)};
        auto&      null_type{builtin(types::type_kind::NULLPTR)};
        const auto ptr{TRY(as_runtime(op, src))};
        return gir::value{
            builder_.emit_binary(
                gir::instruction_kind::NE,
                ptr,
                constant(comp_.constants().intern(ip::nullptr_value{}, null_type), null_type),
                bool_type),
            bool_type};
    }

    if (type.get_kind() != types::type_kind::BOOL) {
        // An `Unwrappable` condition is unwrapped, which a capture has to receive
        if (TRY(unwrap{*this}.unwrap_shape_of(type, src))) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_UNWRAP_CAPTURE,
                                fmt::format("A condition on a '{}' unwraps it, so it needs a "
                                            "capture; write `|_|` to ignore the payload",
                                            comp_.ctx().type_display_name(type)));
        }

        return comp_.report(
            u_, src, sema::error::TYPE_MISMATCH, messages::condition_not_bool(comp_.ctx(), type));
    }

    return as_runtime(op, src);
}

auto analyzer::unrolls(ref r) const -> bool {
    const auto inst{as_inst(r)};
    return inst && std::ranges::contains(unrolling_, *inst, &unrolled_loop::inst);
}

auto analyzer::target_of(ref r) -> target& {
    const auto inst{*as_inst(r)};
    for (auto& t : targets_ | std::views::reverse) {
        if (t.inst == inst) { return t; }
    }

    UNREACHABLE("AstGen only breaks to an enclosing block or loop");
}

auto analyzer::arrive(target& t, const operand& value, const source& src) -> void {
    if (!t.exit) { t.exit = new_segment(); }

    // A type from an arm a known condition skips never reaches the merge
    const auto known{comptime_value(value)};
    if (untaken_ == 0 || !known || !comp_.constants().is_type(*known)) {
        t.arrivals.emplace_back<incoming>(
            {.seg = builder_.get_segment()->get_id(), .value = value, .src = src});
    }
    emit_goto(*t.exit);
}

auto analyzer::merge_holds_literals(merge_ref m) const -> bool {
    return std::ranges::any_of(merges_[m.index].arrivals, [&](const incoming& arrival) {
        const auto inner{arrival.value.as_opt<merge_ref>()};
        return inner ? merge_holds_literals(*inner) : is_untyped_literal(arrival.value);
    });
}

auto analyzer::merge_is_numeric(merge_ref m) -> bool {
    return std::ranges::all_of(merges_[m.index].arrivals, [&](const incoming& arrival) {
        if (const auto inner{arrival.value.as_opt<merge_ref>()}) {
            return merge_is_numeric(*inner);
        }
        if (arrival.value.is<cast_ref>()) { return true; }
        return !is_untyped_literal(arrival.value) && comptime_value(arrival.value) &&
               types::is_comptime_numeric(type_of(arrival.value).get_kind());
    });
}

auto analyzer::finish_merge(const std::vector<incoming>& arrivals,
                            gir::segment_id              merge,
                            const source&                src) -> result<operand> {
    switch_to(merge);
    if (arrivals.empty()) {
        builder_.emit_unreachable();
        return void_value();
    }

    // Types only exist at compile time, so a runtime branch can't choose between them
    if (std::ranges::all_of(arrivals,
                            [&](const incoming& arrival) {
                                const auto known{comptime_value(arrival.value)};
                                return known && comp_.constants().is_type(*known);
                            }) &&
        arrivals.size() > 1) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "A type computed by an expression must be known at compile time");
    }

    std::vector<operand> values;
    values.reserve(arrivals.size());
    bool all_void{true};
    bool all_untyped_constants{true};
    bool all_untyped_literals{true};
    bool casts_and_numbers{true};
    bool any_cast{false};
    // Every arm untyped, numbers and literals alike, as `6` beside `.none`
    bool all_untyped{true};
    for (const auto& arrival : arrivals) {
        values.emplace_back(arrival.value);

        // An inner merge still waiting for its type waits with this one
        if (const auto inner{arrival.value.as_opt<merge_ref>()}) {
            all_void    = false;
            all_untyped = false;
            if (merge_holds_literals(*inner)) {
                all_untyped_constants = false;
            } else {
                all_untyped_literals = false;
            }
            continue;
        }

        // An untyped literal has no type of its own to check here
        const bool literal{is_untyped_literal(arrival.value)};
        all_untyped_literals = all_untyped_literals && literal;
        if (literal) {
            const bool cast{arrival.value.is<cast_ref>()};
            all_void              = false;
            all_untyped_constants = false;
            casts_and_numbers     = casts_and_numbers && cast;
            any_cast              = any_cast || cast;
            continue;
        }

        const auto& type{type_of(arrival.value)};
        if (type.is_poison()) { return stdx::err{stop::POISON}; }
        const bool number{comptime_value(arrival.value) &&
                          types::is_comptime_numeric(type.get_kind())};
        all_void              = all_void && type.get_kind() == types::type_kind::VOID_;
        all_untyped_constants = all_untyped_constants && number;
        all_untyped           = all_untyped && number;
        casts_and_numbers     = casts_and_numbers && number;
    }

    if (all_void) { return void_value(); }

    // Every path carrying the same constant makes the merge that constant
    if (const auto first{comptime_value(arrivals.front().value)};
        first && std::ranges::all_of(arrivals, [&](const incoming& a) {
            return comptime_value(a.value) == first;
        })) {
        return arrivals.front().value;
    }

    // The arms take a type where the merge is used
    if (all_untyped_constants || all_untyped_literals || (any_cast && casts_and_numbers) ||
        all_untyped) {
        merges_.emplace_back<pending_merge>(
            {.seg = merge, .arrivals = arrivals, .materialized = stdx::none});
        return merge_ref{static_cast<u32>(merges_.size() - 1)};
    }

    // Untyped literals, alone or merged from an inner block, take the type the typed arms agree on
    std::erase_if(values, [&](const operand& v) {
        const auto inner{v.as_opt<merge_ref>()};
        return is_untyped_literal(v) || (inner && merge_holds_literals(*inner));
    });
    auto& peer{*TRY(peer_type(values, src))};

    // A runtime array arm meets a slice of it where it is stored
    const auto sliced{[&](const operand& v) {
        return peer.get_kind() == types::type_kind::SLICE &&
               type_of(v).get_kind() == types::type_kind::ARRAY && !comptime_value(v);
    }};

    auto& slot_type{types::is_comptime_numeric(peer.get_kind()) ? comp_.ctx().default_concrete(peer)
                                                                : peer};
    const auto slot{builder_.emit_alloca_in_entry(slot_type)};
    for (const auto& arrival : arrivals) {
        builder_.set_segment(*gir_fn_->get_segment(arrival.seg));
        builder_.set_splice(true);
        const auto arm{sliced(arrival.value) ? array_slice(arrival, arrival.src)
                                             : result<operand>{arrival.value}};
        const auto stored{
            arm ? coerce_to(*arm, slot_type, arrival.src, {.what = use_site::kind::STORE})
                : result<operand>{stdx::err{arm.error()}}};
        const auto value{stored ? as_runtime(*stored, arrival.src) : stdx::err{stored.error()}};
        if (value) { builder_.emit_store(slot, *value); }
        builder_.set_splice(false);

        shift_merge_jump(arrival.seg);
        if (!value) {
            switch_to(merge);
            return stdx::err{value.error()};
        }
    }

    switch_to(merge);
    return gir::value{builder_.emit_load(slot, slot_type), slot_type};
}

auto analyzer::shift_merge_jump(gir::segment_id arm) -> void {
    auto& started{*gir_fn_->get_segment(arm)};
    auto& ended{*builder_.get_segment()};
    if (&ended == &started || !started.has_terminator()) { return; }
    auto& from{started.get_instructions()};
    ended.get_instructions().emplace_back(from.back());
    from.pop_back();
}

auto analyzer::arm_address(const incoming& arm, const source& src) -> result<gir::value> {
    const auto& array{arm.value};
    auto&       type{type_of(array)};
    if (const auto p{array.as_opt<place>()}) { return settle(*p).address; }
    if (const auto s{array.as_opt<slot_value>()}) { return s->address; }
    if (const auto g{array.as_opt<global_ref>()}) {
        return global_place(g->symbol, *g->type, true).address;
    }

    // A value the arm just loaded is sliced where it was loaded from
    if (const auto v{array.as_opt<gir::value>()}) {
        if (const auto from{unload(*gir_fn_->get_segment(arm.seg), *v, type)}) { return *from; }
    }

    return spill(TRY(as_runtime(array, src)), type, false).address;
}

auto analyzer::unload(gir::segment& seg, const gir::value& v, types::type& type, bool only_global)
    -> stdx::option<gir::value> {
    auto&      insts{seg.get_instructions()};
    const auto skip{seg.has_terminator() ? usize{2} : usize{1}};
    if (insts.size() < skip) { return stdx::none; }
    const auto last{insts.end() - static_cast<std::ptrdiff_t>(skip)};
    if ((*last)->kind != gir::instruction_kind::LOAD || (*last)->result != v.data ||
        (*last)->operands.empty() || !(*last)->operands.front().type) {
        return stdx::none;
    }

    // A global's address comes right before the load that reads it
    if (only_global) {
        if (last == insts.begin()) { return stdx::none; }
        const auto& address{**std::prev(last)};
        if (address.kind != gir::instruction_kind::GLOBAL_ADDR ||
            address.result != (*last)->operands.front().data) {
            return stdx::none;
        }
    }

    const auto from{(*last)->operands.front().data};
    insts.erase(last);
    return gir::value{from, type};
}

auto analyzer::is_constant_global(const gir::value& address) -> bool {
    if (!gir_fn_) { return false; }
    const auto def{[&](const gir::value& v) -> stdx::option<const gir::instruction&> {
        for (u32 id{0};; ++id) {
            const auto seg{gir_fn_->get_segment_opt(gir::segment_id{id})};
            if (!seg) { return stdx::none; }
            for (const auto& inst : seg->get_instructions()) {
                if (inst->result == v.data) { return *inst; }
            }
        }
    }};

    // A field or element of a constant global is in its read-only memory too
    for (auto at{def(address)}; at;) {
        if (at->kind == gir::instruction_kind::GLOBAL_ADDR) { return at->is_const; }
        if (at->kind != gir::instruction_kind::GET_ELEMENT_PTR || at->operands.empty()) { break; }
        at = def(at->operands[0]);
    }
    return false;
}

auto analyzer::array_slice(const incoming& arm, const source& src) -> result<operand> {
    const auto address{TRY(arm_address(arm, src))};
    return operand{TRY(slice_of_array(address, type_of(arm.value)))};
}

auto analyzer::analyze_block(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    rec.skip_str();
    const auto body{rec.body_field()};
    if (is_comptime()) { return run_block(inst, body); }

    targets_.emplace_back<target>(
        {.inst = inst, .exit = stdx::none, .repeat = stdx::none, .arrivals = {}});
    ++block_depth_;
    const auto out{analyze_body(body)};
    --block_depth_;
    auto t{std::move(targets_.back())};
    targets_.pop_back();
    const auto flowed{TRY(out)};
    if (!t.exit) { return flowed.yielded.value_or(void_value()); }
    if (flowed.yielded && !terminated()) { arrive(t, *flowed.yielded, src); }
    return finish_merge(t.arrivals, *t.exit, src);
}

auto analyzer::note_arm(inst_id inst, bool taken) -> void {
    const bool field_type{scope_ && !fn_ && !scope_->sealed &&
                          scope_->state == nominal_state::FIELDS_RESOLVING};
    if (field_type) { scope_->picked_arms.insert_or_assign(inst, taken); }
}

auto analyzer::analyze_condbr(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  cond_ref{*rec.ref_field()};
    const auto  then_body{rec.body_field()};
    const auto  else_body{rec.body_field()};
    const auto  cond_src{as_inst(cond_ref).transform([&](inst_id i) { return src_of(i); })};
    const auto  given{resolve_value(cond_ref, src)};

    if (is_comptime() && comp_.indexes_branches() && (!given || is_unknown(*given))) {
        return index_branches(then_body, else_body);
    }
    const auto cond{TRY(given)};
    if (is_comptime()) {
        const bool taken{TRY(known_bool(cond, cond_src.value_or(src)))};
        note_arm(inst, taken);
        const auto out{TRY(analyze_body(taken ? then_body : else_body))};
        if (jump_) { return void_value(); }
        return out.yielded.value_or(void_value());
    }

    // Both arms are analyzed even when the condition is known when not comptime
    auto       c{TRY(condition(cond, cond_src.value_or(src)))};
    const auto then_seg{new_segment()};
    const auto else_seg{new_segment()};
    const auto merge{new_segment()};

    // With a known `bool` condition only the taken arm reaches the merge
    stdx::option<bool> known;
    if (const auto index{comptime_value(cond)}) {
        if (const auto b{known_as<bool>(comp_.constants(), *index)}) { known = *b; }
    }

    // A statement `if` whose condition folds through immutable bindings takes one arm
    if (!known && yields_nothing(then_body) && yields_nothing(else_body)) {
        known = folded_condition(cond_ref, cond_src.value_or(src));
        if (known) { c = constant(comp_.constants().intern(*known, type_of(cond)), type_of(cond)); }
    }

    apply_branch_hints(builder_.emit_cond_goto(c, then_seg, else_seg), then_body, else_body);
    std::vector<incoming> arrivals;
    const auto            branch{runtime_branch()};
    for (const auto& [seg, body, taken] :
         {std::tuple{then_seg, then_body, known.value_or(true)},
          std::tuple{else_seg, else_body, !known.value_or(false)}}) {
        // The arm a known condition skips keeps its type errors, but no value it would compute
        switch_to(seg);
        const auto reported{comp_.diagnostic_count()};
        const bool skipped{known && !taken};
        untaken_ += skipped ? 1 : 0;
        const auto analyzed{analyze_body(body)};
        untaken_ -= skipped ? 1 : 0;
        if (known && !taken && comp_.drop_value_errors(reported)) {
            // An arm cut short by a dropped error leaves the segments it opened unreachable
            const auto here{builder_.get_segment()->get_id()};
            for (auto at{std::to_underlying(merge) + 1};
                 gir_fn_->get_segment_opt(gir::segment_id{at});
                 ++at) {
                if (gir::segment_id{at} == here) { continue; }
                switch_to(gir::segment_id{at});
                if (!terminated()) { builder_.emit_unreachable(); }
            }

            switch_to(here);
            if (!terminated()) { builder_.emit_unreachable(); }
            continue;
        }

        const auto out{TRY(analyzed)};
        if (out.yielded && !terminated()) {
            if (taken) {
                arrivals.emplace_back<incoming>(
                    {.seg = builder_.get_segment()->get_id(), .value = *out.yielded, .src = src});
            }

            emit_goto(merge);
        }
    }

    return finish_merge(arrivals, merge, src);
}

auto analyzer::index_unless_run(result<operand> ran, gsl::span<const inst_id> body)
    -> result<operand> {
    if (ran || !comp_.indexes_branches()) { return ran; }
    DISCARD(index_unjudged(body));
    return void_value();
}

auto analyzer::analyze_loop(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    rec.skip_str();
    const auto loop_flags{rec.u32_field()};
    const auto cond_body{rec.body_field()};
    const auto body{rec.body_field()};
    const auto cont_body{rec.body_field()};
    const auto else_body{rec.body_field()};
    if (is_comptime()) { return index_unless_run(run_loop(inst), body); }

    // An unrolled loop runs its control at compile time and copies its body per iteration
    if ((loop_flags & flags::UNROLL) != 0) {
        const auto unrolled{unrolling(inst)};
        return index_unless_run(run_loop(inst), body);
    }

    // `while (x) |v|` runs `x.branch()` on every iteration
    const bool                unwraps{(loop_flags & flags::UNWRAPS) != 0};
    const auto                unwrapping{unwraps ? stdx::option<loop_captures>{captures_of(
                                                       u_.source->ast, *src.as_opt<ast::node_id>())}
                                                 : stdx::none};
    stdx::option<flow_result> flow;
    stdx::option<unwrap_shape> shape;
    const auto                 branch{runtime_branch()};
    unwrap                     unwrapper{*this};
    const auto                 subject{unwrapper.subject_scope(
        inst, unwraps ? mod().data_of(cond_body.back()).un.operand : to_ref(well_known::none))};

    const bool has_cond{(loop_flags & flags::HAS_COND) != 0};
    const bool do_while{(loop_flags & flags::DO_WHILE) != 0};
    const auto cond_seg{has_cond ? stdx::option<gir::segment_id>{new_segment()} : stdx::none};
    const auto body_seg{new_segment()};
    const auto cont_seg{cont_body.empty() ? stdx::none
                                          : stdx::option<gir::segment_id>{new_segment()}};
    const auto else_seg{else_body.empty() ? stdx::none
                                          : stdx::option<gir::segment_id>{new_segment()}};
    const auto exit{new_segment()};
    const auto repeat{cont_seg.value_or(cond_seg.value_or(body_seg))};
    targets_.emplace_back<target>({.inst = inst, .exit = exit, .repeat = repeat, .arrivals = {}});
    const auto pop{gsl::finally([this] { targets_.pop_back(); })};

    // The segment the condition's false edge leaves from, for the loop's normal exit
    stdx::option<gir::segment_id> normal_exit;
    const auto                    analyze_cond{[&] -> result<void> {
        switch_to(*cond_seg);
        const auto out{TRY(analyze_body(cond_body))};

        // A condition that always returns or traps never reaches the body or the exit
        if (terminated()) { return {}; }
        ASSERT(out.yielded, "a condition whose segment goes on yields its value");

        if (unwrapping) {
            const auto cond_ref{mod().data_of(cond_body.back()).un.operand};
            const auto cond_src{as_inst(cond_ref).transform([&](inst_id i) { return src_of(i); })};
            shape.emplace(TRY(unwrap{*this}.capture_shape(
                *out.yielded, unwrapping->else_capture, "while", cond_src.value_or(src), src)));
            flow.emplace(TRY(unwrap{*this}.emit_flow(cond_ref, *out.yielded, *shape, src)));
            normal_exit = builder_.get_segment()->get_id();
            builder_.emit_cond_goto(flow->is_break, else_seg.value_or(exit), body_seg);
            return {};
        }

        const auto c{TRY(condition(*out.yielded, src))};
        normal_exit = builder_.get_segment()->get_id();

        // A condition known to hold never exits, so only a `break` or `return` leaves the loop
        if (const auto known{c.literal_opt<bool>(comp_.constants())}; known && *known) {
            emit_goto(body_seg);
            return {};
        }

        builder_.emit_cond_goto(c, body_seg, else_seg.value_or(exit));
        return {};
    }};

    emit_goto(has_cond && !do_while ? *cond_seg : body_seg);
    if (has_cond && !do_while) { TRY(analyze_cond()); }

    // The payload is captured again where the continuation reads it
    const auto capture_payload{[&] -> result<void> {
        if (!flow) { return {}; }
        const auto captured{
            TRY(unwrap{*this}.payload_capture(*unwrapping->payload_capture, *flow, *shape))};
        unwrap{*this}.bind_unwrapped(body, 0, captured);
        return unwrapper.note_taken(unwrapping->payload_capture, *shape->output);
    }};

    switch_to(body_seg);
    TRY(capture_payload());
    DISCARD(TRY(analyze_body(body)));
    if (!terminated()) { emit_goto(repeat); }
    if (cont_seg) {
        switch_to(*cont_seg);
        TRY(capture_payload());
        DISCARD(TRY(analyze_body(cont_body)));
        if (!terminated()) { emit_goto(cond_seg.value_or(body_seg)); }
    }

    if (has_cond && do_while) { TRY(analyze_cond()); }

    stdx::option<incoming> normal;
    if (else_seg) {
        switch_to(*else_seg);
        if (flow && unwrapping->else_capture) {
            unwrap{*this}.bind_unwrapped(
                else_body, 1, unwrap{*this}.residual_capture(*flow, *shape));
        }
        if (flow) { TRY(unwrapper.note_taken(unwrapping->else_capture, *shape->residual)); }

        const auto out{TRY(analyze_body(else_body))};
        if (out.yielded && !terminated()) {
            normal.emplace(builder_.get_segment()->get_id(), *out.yielded, src);
            emit_goto(exit);
        }
    } else if (normal_exit) {
        normal.emplace(*normal_exit, void_value(), src);
    }

    auto arrivals{targets_.back().arrivals};
    if (normal) { arrivals.emplace_back<incoming>(std::move(*normal)); }
    return finish_merge(arrivals, exit, src);
}

auto analyzer::unrolled_jump(ref to, bool is_break, const source& src) -> result<void> {
    if (is_comptime() || unrolling_.empty()) { return {}; }
    const auto  name{is_break ? "break" : "continue"};
    const auto  code{is_break ? sema::error::UNROLLED_LOOP_BREAK
                              : sema::error::UNROLLED_LOOP_CONTINUE};
    const auto& inner{unrolling_.back()};
    if (!unrolls(to)) {
        // A target around the unrolled loop has no place in its copied body
        const auto found{std::ranges::find(targets_, *as_inst(to), &target::inst)};
        if (std::cmp_greater_equal(found - targets_.begin(), inner.targets)) { return {}; }
        return comp_.report(
            u_, src, code, fmt::format("'{}' cannot target a loop outside an unrolled loop", name));
    }

    // Each copy of the body leaves or repeats at compile time, so the jump can't be runtime's
    const auto own{std::ranges::find(unrolling_, *as_inst(to), &unrolled_loop::inst)};
    if (runtime_depth_ <= own->runtime_depth) { return {}; }
    return comp_.report(u_,
                        src,
                        code,
                        fmt::format("'{}' inside an unrolled loop is only allowed within "
                                    "compile-time control flow{}",
                                    name,
                                    is_break ? "" : " (such as `if comptime`)"));
}

auto analyzer::analyze_break(inst_id inst) -> result<operand> {
    const auto& d{mod().data_of(inst)};
    const auto& src{src_of(inst)};
    if (is_comptime()) { TRY(drops{*this}.keep_known(d.bin.rhs)); }
    const auto value{TRY(resolve_value(d.bin.rhs, src))};
    TRY(unrolled_jump(d.bin.lhs, true, src));
    if (is_comptime() || unrolls(d.bin.lhs)) {
        jump_.emplace(jump::kind::BREAK, *as_inst(d.bin.lhs), value, inst);
        return void_value();
    }

    arrive(target_of(d.bin.lhs), value, src);
    return void_value();
}

auto analyzer::analyze_repeat(inst_id inst) -> result<operand> {
    const auto& operand_ref{mod().data_of(inst).un.operand};
    TRY(unrolled_jump(operand_ref, false, src_of(inst)));
    if (is_comptime() || unrolls(operand_ref)) {
        jump_.emplace(jump::kind::REPEAT, *as_inst(operand_ref), stdx::none);
        return void_value();
    }

    const auto& t{target_of(operand_ref)};
    emit_goto(*t.repeat);
    return void_value();
}

auto analyzer::closures_reached(ref written) -> std::vector<inst_id> {
    std::vector<inst_id>                  found;
    std::vector<ref>                      pending{written};
    ankerl::unordered_dense::set<inst_id> visited;
    while (!pending.empty()) {
        const auto inst{as_inst(pending.back())};
        pending.pop_back();
        if (!inst || !visited.insert(*inst).second) { continue; }

        auto rec{record(*inst)};
        switch (mod().tag_of(*inst)) {
        case tag::closure: found.emplace_back(*inst); break;
        case tag::let_value:
            rec.skip_str();
            DISCARD(rec.ref_field());
            pending.emplace_back(*rec.ref_field());
            break;
        case tag::init_struct:
            rec.skip_ref();
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                rec.skip_str();
                pending.emplace_back(*rec.ref_field());
            }
            break;
        case tag::with_init:
            pending.emplace_back(*rec.ref_field());
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                rec.skip_str();
                pending.emplace_back(*rec.ref_field());
            }
            break;
        case tag::init_array: {
            rec.skip_ref();
            const auto values{rec.refs_field()};
            pending.insert(pending.end(), values.begin(), values.end());
            break;
        }
        case tag::array_lit: {
            rec.skip_ref().skip_ref().skip_u32();
            const auto items{rec.refs_field()};
            pending.insert(pending.end(), items.begin(), items.end());
            break;
        }
        default: break;
        }
    }
    return found;
}

auto analyzer::reject_closure_escape(ref written, const operand& value, const source& src)
    -> result<void> {
    // A capturing generic's value is a function type, its environment the closure behind it
    const auto closure_of{[&](const operand& op) -> stdx::option<const types::closure_t&> {
        const auto generic{comp_.closure_generic(type_of(op))};
        auto&      env_type{generic && generic->env ? *generic->env->type : type_of(op)};
        return env_type.get_data().as_opt<types::closure_t>();
    }};
    // A capture borrowed from this frame, and the capture clause entry that copies it instead
    struct borrow {
        std::string_view name;
        std::string      copy;
    };
    const auto borrowed{[](const types::closure_t& closure) {
        std::vector<borrow> borrows;
        for (const auto& capture : closure.captures) {
            const bool written{capture.mode == types::capture_mode::MUT_REF};
            if (!written && capture.mode != types::capture_mode::REF) { continue; }
            // A capturing generic is borrowed mutably only to be called, which a plain copy can be
            const bool keeps_writes{written && !capture.captured_type->is_generic_value()};
            borrows.emplace_back<borrow>({
                .name = capture.name,
                .copy = fmt::format("{}{}", keeps_writes ? "mut " : "", capture.name),
            });
        }
        return borrows;
    }};
    const auto quoted{[](const std::vector<borrow>& borrows, auto part) {
        std::string out;
        for (const auto& b : borrows) {
            out += fmt::format("{}'{}'", out.empty() ? "" : ", ", std::invoke(part, b));
        }
        return out;
    }};
    const bool generic{comp_.closure_generic(type_of(value)).has_value()};

    // One fix copies every borrowed name, since copying only some leaves the closure borrowing
    const auto copy_fixes{[&](inst_id literal, const std::vector<borrow>& borrows) {
        std::vector<diagnostic_fix> fixes;
        const auto                  node{src_of(literal).as_opt<ast::node_id>()};
        if (!node) { return fixes; }
        const auto& tree{u_.source->ast};
        const auto  fn{tree.get_as_opt<ast::function_expr>(*node)};
        if (!fn || !fn->body) { return fixes; }

        std::vector<fix_edit> edits;
        std::string           unlisted;
        for (const auto& b : borrows) {
            const auto listed{std::ranges::find_if(fn->captures, [&](const auto& entry) {
                return tree.get_as<ast::identifier_expr>(entry.name).name == b.name;
            })};
            if (listed == fn->captures.end()) {
                unlisted += fmt::format("{}{}", unlisted.empty() ? "" : ", ", b.copy);
            } else {
                edits.emplace_back(copy_capture_edit(tree, *listed, b.copy));
            }
        }
        if (!unlisted.empty()) { edits.emplace_back(add_capture_edit(tree, *fn, unlisted)); }
        fixes.emplace_back<diagnostic_fix>({
            .title = fmt::format("Copy {} into the closure", quoted(borrows, &borrow::name)),
            .edits = std::move(edits),
        });
        return fixes;
    }};

    // Frame-borrowing literals cannot escape via returns, `let`s, `fn(...)`, or aggregates
    for (const auto literal : closures_reached(written)) {
        const auto made{values_.find(literal)};
        if (made == values_.end()) { continue; }
        const auto closure{closure_of(made->second)};
        const auto borrows{closure ? borrowed(*closure) : std::vector<borrow>{}};
        if (borrows.empty()) { continue; }
        const bool direct{closure_of(value).has_value()};
        const auto listed{quoted(borrows, &borrow::name)};
        const auto advice{fmt::format("list {} in its capture clause to copy {}",
                                      quoted(borrows, &borrow::copy),
                                      borrows.size() == 1 ? "it" : "them")};
        return comp_.report(
            u_,
            src,
            sema::error::ILLEGAL_CLOSURE_ESCAPE,
            direct ? fmt::format("{} borrows {} from its enclosing function and cannot be "
                                 "returned directly; {}",
                                 generic ? "Generic function" : "Closure",
                                 listed,
                                 advice)
                   : fmt::format("The returned value holds a closure that borrows {} from its "
                                 "enclosing function; {}",
                                 listed,
                                 advice),
            stdx::none,
            copy_fixes(literal, borrows));
    }

    // An erased callable borrows its closure's environment from this frame
    const auto closure{closure_of(value)};
    if (!closure || closure->captures.empty()) { return {}; }
    const auto erased{fn_->return_type->get_data().as_opt<types::function>()};
    if (erased && erased->erased) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_CLOSURE_ESCAPE,
                            fmt::format("A capturing {} erased into `dyn Fn(...)` borrows its "
                                        "environment from this function and cannot be returned; "
                                        "return it by its own type with an `auto` return instead",
                                        generic ? "generic function" : "closure"));
    }

    return {};
}

auto analyzer::reject_escaping_borrow(ref written, std::string_view callee) -> result<void> {
    // A parameter handed on is whatever a caller wrote, which only its own mark gets checked
    std::vector<ref>                      pending{written};
    ankerl::unordered_dense::set<inst_id> visited;
    while (!pending.empty()) {
        const auto inst{as_inst(pending.back())};
        pending.pop_back();
        if (!inst || !visited.insert(*inst).second) { continue; }
        const auto kind{mod().tag_of(*inst)};
        if (kind == tag::move || kind == tag::load) {
            pending.emplace_back(mod().data_of(*inst).un.operand);
        } else if (kind == tag::let_value) {
            auto rec{record(*inst)};
            rec.skip_str();
            DISCARD(rec.ref_field());
            pending.emplace_back(*rec.ref_field());
        }
        if (kind != tag::param) { continue; }

        auto       rec{record(*inst)};
        const auto name{rec.str_field()};
        rec.skip_body().skip_body();
        const auto bits{rec.u32_field()};
        if ((bits & (flags::PARAM_ESCAPING | flags::PARAM_SELF)) != 0) { continue; }
        std::vector<diagnostic_fix> fixes;
        const auto                  node{src_of(*inst).as_opt<ast::node_id>()};
        if (node && (bits & flags::PARAM_COMPTIME_WRITTEN) == 0) {
            const auto at{u_.source->ast.location_of(*node)};
            fixes.emplace_back<diagnostic_fix>({
                .title = fmt::format("Mark '{}' `@[escaping]`", name),
                .edits = {{.span        = {at, at},
                           .replacement = "@[escaping] ",
                           .file        = u_.source->path}},
            });
        }
        return comp_.report(
            u_,
            src_of(*inst),
            sema::error::UNMARKED_ESCAPING_PARAMETER,
            fmt::format("'{}' is handed on to '{}', which keeps it after this function returns; "
                        "mark it `@[escaping]` so that what callers pass for it is checked too",
                        name,
                        callee),
            stdx::none,
            std::move(fixes));
    }

    // What this function captured itself lives where it was made, further out than this frame
    const auto own{fn_ && fn_->env ? fn_->env->type->get_data().as_opt<types::closure_t>()
                                   : stdx::none};
    for (const auto literal : closures_reached(written)) {
        const auto made{values_.find(literal)};
        if (made == values_.end()) { continue; }
        const auto generic{comp_.closure_generic(type_of(made->second))};
        auto&      env{generic && generic->env ? *generic->env->type : type_of(made->second)};
        const auto closure{env.get_data().as_opt<types::closure_t>()};
        if (!closure) { continue; }
        for (const auto& capture : closure->captures) {
            const bool by_ref{capture.mode == types::capture_mode::REF ||
                              capture.mode == types::capture_mode::MUT_REF};
            const bool outer{
                own &&
                std::ranges::contains(own->captures, capture.name, &types::closure_capture::name)};
            if (!by_ref || outer) { continue; }
            return comp_.report(
                u_,
                src_of(literal),
                sema::error::ILLEGAL_CLOSURE_ESCAPE,
                fmt::format("Closure borrows '{}' from the function it is written in, and '{}' "
                            "keeps it after that function returns; declare '{}' further out, or "
                            "list it in the capture clause to copy it",
                            capture.name,
                            callee,
                            capture.name));
        }
    }
    return {};
}

auto analyzer::return_outside_function(const source& src) -> result<operand> {
    return comp_.report(
        u_, src, sema::error::ILLEGAL_CONTROL_FLOW, "A return must be inside a function body");
}

auto analyzer::check_return_bound(types::type& ret, const source& src) -> result<void> {
    if (return_bound_checked_ || ret.is_poison() || ret.get_kind() == types::type_kind::AUTO) {
        return {};
    }
    return_bound_checked_ = true;

    const auto& ctx{comp_.ctx()};
    const auto& m{*fn_->owner->uir};
    for (const auto bound : func_return_bound(m, fn_->func)) {
        const auto& at{m.src_of(bound.back())};
        auto&       iface{*TRY(eval_type(bound, at))};
        if (!types::is_bound_kind(iface.get_kind())) {
            return comp_.report(u_,
                                at,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("An `impl` return type must name an interface; found "
                                            "`{}`",
                                            ctx.type_display_name(iface)));
        }
        if (TRY(comp::conformance{comp_}.implements(ret, iface))) { continue; }
        auto why{TRY(comp::conformance{comp_}.unmet_binding(ret, iface))};
        if (!why) { why = TRY(comp::markers{comp_}.explained(ret, iface)); }
        const auto name{fn_->source_name.empty() ? std::string{m.string(m.decl_at(fn_->decl).name)}
                                                 : fn_->source_name};
        return comp_.report(u_,
                            src,
                            sema::error::UNSATISFIED_BOUND,
                            fmt::format("'{}' returns `{}`, which does not implement `{}`{}",
                                        name,
                                        ctx.type_display_name(ret),
                                        ctx.type_display_name(iface),
                                        why ? fmt::format(": {}", *why) : std::string{}),
                            comp::conformance{comp_}.denial_note(ret, iface));
    }
    return {};
}

auto analyzer::analyze_ret(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    if (!fn_) { return return_outside_function(src); }
    // A compile-time frame's body ends, and its frame hands back what it returned
    if (generating_ && frame_body_) {
        auto output{void_value()};
        if (generating_->kind == frame_kind::ASYNC) {
            const auto value{TRY(resolve_value(mod().data_of(inst).un.operand, src))};
            output = TRY(coerce_to(value,
                                   *generating_->yields,
                                   src,
                                   {.what               = use_site::kind::RETURN,
                                    .from               = mod().data_of(inst).un.operand,
                                    .computes_in_target = true}));
        }
        jump_ = jump{.what = jump::kind::RETURN, .target = {}, .value = output};
        return void_value();
    }
    if (generating_ && generating_->kind != frame_kind::ASYNC) {
        generators{*this}.finish_generator();
        return void_value();
    }
    TRY(reject_unlabeled_loop(mod().data_of(inst).un.operand, src));
    // An `async fn` returns its output ready, as what its body hands back
    if (generating_) {
        const auto value{TRY(resolve_value(mod().data_of(inst).un.operand, src))};
        const auto output{TRY(coerce_to(value,
                                        *generating_->yields,
                                        src,
                                        {.what               = use_site::kind::RETURN,
                                         .from               = mod().data_of(inst).un.operand,
                                         .computes_in_target = true}))};
        TRY(generators{*this}.finish_async(output, src));
        return void_value();
    }
    auto value{TRY(resolve_value(mod().data_of(inst).un.operand, src))};
    TRY(reject_closure_escape(mod().data_of(inst).un.operand, value, src));

    // An untyped `.{ ... }` returned with no type to take has the type its values make, as a pack
    // does. A `Ctor(auto)` return type settles the literal on an instance of its own
    const bool inferred{fn_->return_type->get_kind() == types::type_kind::AUTO &&
                        !fn_->return_type->get_data().is<types::ctor_pattern>()};
    if ((inferred && is_aggregate_literal(value)) || value.is<pack_ref>()) {
        value = TRY(concrete(value, src));
    }

    // Collecting the types an inferred return meets records each and leaves
    if (collected_returns_ && fn_->return_type->get_kind() == types::type_kind::AUTO) {
        auto& type{type_of(value)};
        if (types::is_numeric(type.get_kind()) || !is_untyped_literal(value)) {
            collected_returns_->emplace_back(&type);
        }

        if (!is_comptime()) { builder_.emit_return(); }
        return void_value();
    }

    // An inferred return type is the first returned value's
    if (fn_->infers_return && fn_->return_type->get_kind() == types::type_kind::AUTO) {
        // A cast inferring its target has none to take from an inferred return
        if (const auto cast{value.as_opt<cast_ref>()}) {
            return cast_target_inferred(*cast, stdx::none);
        }

        // An untyped number returns as its default type, which later returns must fit
        const auto pattern{fn_->return_type->get_data().as_opt<types::ctor_pattern>()};
        if (types::is_comptime_numeric(type_of(value).get_kind())) {
            fn_->return_type = &comp_.ctx().default_concrete(type_of(value));
        } else if (pattern && awaits_type(value)) {
            // `.empty` returned as an `Option(auto)` takes the instance the pattern settles on
            fn_->return_type = TRY(settled_instance(*pattern, value, src));
        } else if (is_untyped_literal(value)) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_AUTO_USAGE,
                                "An untyped `.{ ... }` or `.name` gives an inferred return no type "
                                "to take; write the function's return type");
        } else {
            fn_->return_type = &inferred_type(value);
        }
    }

    auto& ret{*fn_->return_type};
    TRY(check_return_bound(ret, src));

    // A `mut?` result takes its mutability from a `mut?` parameter, never a view of its own
    const auto view{[](const types::type& t) {
        return t.get_kind() == types::type_kind::REFERENCE ||
               t.get_kind() == types::type_kind::POINTER || t.get_kind() == types::type_kind::SLICE;
    }};
    if (ret.is_poly() && view(ret) && view(type_of(value)) && !type_of(value).is_poly()) {
        return comp_.report(u_,
                            src,
                            sema::error::RETURN_TYPE_MISMATCH,
                            fmt::format("Return value of type '{}' is not assignable to function "
                                        "return type '{}'",
                                        comp_.ctx().type_display_name(type_of(value)),
                                        comp_.ctx().type_display_name(ret)));
    }

    const auto returned{TRY(coerce_to(value,
                                      ret,
                                      src,
                                      {.what               = use_site::kind::RETURN,
                                       .from               = mod().data_of(inst).un.operand,
                                       .computes_in_target = true}))};
    if (is_comptime()) {
        // A `let mut` returned as an immutable type takes that type, which its readers fold
        auto&      pool{comp_.constants()};
        const auto index{TRY(require_comptime(returned, src))};
        TRY(reject_escaping_memory(index, src));
        auto& type{type_of(returned)};
        auto  kept{returned};
        if (&type != &ret && !pool.is_type(index) && types::is_same_unqualified(type, ret)) {
            kept = operand{pool.intern(ip::value_data{pool.value_at(index).data}, ret)};
        }

        jump_.emplace(jump::kind::RETURN, stdx::none, kept);
        return void_value();
    }

    // An address of a local or parameter dangles once the function returns
    if ((ret.get_kind() == types::type_kind::POINTER ||
         ret.get_kind() == types::type_kind::REFERENCE) &&
        addresses_frame(mod().data_of(inst).un.operand)) {
        return comp_.report(u_,
                            src,
                            sema::error::ESCAPING_LOCAL_REFERENCE,
                            "Returning a reference into a local, which ends with this function's "
                            "frame");
    }

    if (ret.get_kind() == types::type_kind::VOID_) {
        builder_.emit_return();
    } else {
        builder_.emit_return(TRY(as_runtime(returned, src)));
    }

    return void_value();
}

auto analyzer::analyze_ret_value(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    if (!fn_) { return return_outside_function(src); }
    if (is_comptime()) { TRY(drops{*this}.keep_known(mod().data_of(inst).un.operand)); }
    auto  value{TRY(resolve_value(mod().data_of(inst).un.operand, src))};
    auto& ret{*fn_->return_type};
    if (ret.get_kind() == types::type_kind::AUTO) { return value; }

    auto returned{TRY(coerce_to(value, ret, src, {.what = use_site::kind::RETURN}))};
    if (is_comptime() || ret.get_kind() == types::type_kind::VOID_) { return returned; }
    return operand{TRY(as_runtime(returned, src))};
}

auto analyzer::reject_unlabeled_loop(ref value, const source& src) -> result<void> {
    // Only a labeled loop yields a value, through `break :label v`
    const auto inst{as_inst(value)};
    if (!inst || mod().tag_of(*inst) != tag::loop) { return {}; }
    record_reader rec{record(*inst)};
    if (!rec.str_field().empty()) { return {}; }
    return comp_.report(
        u_,
        src,
        sema::error::TYPE_MISMATCH,
        "A loop without a label has no value; label it and leave it with `break :label value`");
}

auto analyzer::addresses_frame(ref returned) -> bool {
    const auto taken{as_inst(returned)};
    if (!taken ||
        (mod().tag_of(*taken) != tag::ref_of && mod().tag_of(*taken) != tag::address_of)) {
        return false;
    }

    // A field or element lives in its object, which a pointer, reference or slice doesn't
    const auto indirect{[&](inst_id object) {
        const auto found{values_.find(object)};
        if (found == values_.end()) { return false; }
        const auto kind{type_of(found->second).get_kind()};
        return kind == types::type_kind::POINTER || kind == types::type_kind::REFERENCE ||
               kind == types::type_kind::SLICE;
    }};
    const auto object_of{[&](inst_id i) -> stdx::option<inst_id> {
        const auto r{record(i).ref_field()};
        return r ? as_inst(*r) : stdx::none;
    }};
    auto       at{object_of(*taken)};
    while (at) {
        switch (mod().tag_of(*at)) {
        case tag::field_ptr:
        case tag::field_val:
        case tag::elem_ptr:  {
            const auto object{object_of(*at)};
            if (!object || indirect(*object)) { return false; }
            at = object;
            break;
        }
        case tag::elem_val: {
            const auto object{as_inst(mod().data_of(*at).bin.lhs)};
            if (!object || indirect(*object)) { return false; }
            at = object;
            break;
        }
        case tag::load:      at = as_inst(mod().data_of(*at).un.operand); break;
        case tag::alloc_mut:
        case tag::let_value: return true;
        case tag::param:     return !indirect(*at) && !is_comptime_param(*at);
        default:             return false;
        }
    }

    return false;
}

auto analyzer::is_comptime_param(inst_id param) const -> bool {
    record_reader p{record(param)};
    p.skip_str().skip_body().skip_body();
    return (p.u32_field() & flags::PARAM_COMPTIME) != 0;
}

auto analyzer::yields_nothing(gsl::span<const inst_id> body) const -> bool {
    if (body.empty() || mod().tag_of(body.back()) != tag::yield) { return false; }
    return as_well_known(mod().data_of(body.back()).un.operand) == well_known::void_value;
}

auto analyzer::folded_condition(ref cond, const source& src) -> stdx::option<bool> {
    // Only immutable bindings fold, never a call
    if (reaches_call(cond)) { return stdx::option<bool>{}; }
    const auto index{speculated_value(cond, src)};
    if (!index) { return stdx::option<bool>{}; }
    return known_as<bool>(comp_.constants(), *index).transform([](bool b) { return b; });
}

auto analyzer::speculated_value(ref r, const source& src) -> stdx::option<ip::index> {
    // A failure only means the value stays at runtime, so nothing it records is kept
    const auto before{comp_.speculate()};
    const auto folding{comp_.folding_scope(comp_.folds_for_runtime() || !is_comptime())};
    const auto folded{[&] {
        const auto scope{comptime_scope()};
        return reevaluate(r, src);
    }()};
    comp_.abandon(before);
    if (!folded) { return stdx::option<ip::index>{}; }
    const auto index{comptime_value(*folded)};
    if (!index || comp_.constants().is_type(*index)) { return stdx::option<ip::index>{}; }
    return stdx::option<ip::index>{*index};
}

auto analyzer::known_bool(const operand& op, const source& src) -> result<bool> {
    const auto& type{type_of(op)};
    if (type.is_poison()) { return stdx::err{stop::POISON}; }
    if (type.get_kind() != types::type_kind::BOOL) {
        return comp_.report(
            u_, src, sema::error::TYPE_MISMATCH, messages::condition_not_bool(comp_.ctx(), type));
    }

    const auto index{TRY(require_comptime(op, src))};
    if (const auto known{known_as<bool>(comp_.constants(), index)}) { return *known; }
    if (comp_.checking_bounds()) { return stdx::err{stop::POISON}; }
    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        "Can't branch on an undefined 'bool' at compile time");
}

auto analyzer::run_block(inst_id inst, gsl::span<const inst_id> body) -> result<operand> {
    ++block_depth_;
    const auto analyzed{analyze_body(body)};
    --block_depth_;
    const auto out{TRY(analyzed)};
    if (!jump_) { return out.yielded.value_or(void_value()); }
    if (jump_->what != jump::kind::BREAK || jump_->target != inst) { return void_value(); }

    // The `break`s after this one were never analyzed, so it alone gave the block its type
    if (jump_->from && *jump_->from != body.back()) {
        early_breaks_.insert_or_assign(inst, *jump_->from);
    }
    auto value{std::move(*jump_->value)};
    jump_.reset();
    return value;
}

auto analyzer::note_break_origin(decl_id decl, gsl::span<const inst_id> value_body) -> void {
    if (value_body.empty() || mod().tag_of(value_body.back()) != tag::yield) { return; }
    const auto block{as_inst(mod().data_of(value_body.back()).un.operand)};
    if (!block) { return; }

    const auto found{early_breaks_.find(*block)};
    if (found == early_breaks_.end()) { return; }
    auto rec{record(*block)};
    comp_.note_break_origin(
        u_,
        decl,
        comp_.located_note(u_,
                           src_of(found->second),
                           fmt::format("'{}' took its value and type from this `break :{}`",
                                       mod().string(mod().decl_at(decl).name),
                                       rec.str_field())));
}

auto analyzer::break_origin_at(ref object, const source& src)
    -> stdx::option<compilation::origin_hint> {
    const auto inst{as_inst(object)};
    if (!inst || mod().tag_of(*inst) != tag::decl_val) { return stdx::none; }
    auto note{comp_.break_origin(u_, decl_id{mod().data_of(*inst).un.aux})};
    if (!note) { return stdx::none; }
    return compilation::origin_hint{
        .note = std::move(*note), .origin = u_.source.get(), .span = comp_.span_of(u_, src)};
}

auto analyzer::run_loop(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    rec.skip_str();
    const auto loop_flags{rec.u32_field()};
    const auto cond_body{rec.body_field()};
    const auto body{rec.body_field()};
    const auto cont_body{rec.body_field()};
    const auto else_body{rec.body_field()};
    const bool has_cond{(loop_flags & flags::HAS_COND) != 0};
    const bool do_while{(loop_flags & flags::DO_WHILE) != 0};

    const auto unwrapping{
        (loop_flags & flags::UNWRAPS) != 0
            ? stdx::option<loop_captures>{captures_of(u_.source->ast, *src.as_opt<ast::node_id>())}
            : stdx::none};
    stdx::option<flow_result>  flow;
    stdx::option<unwrap_shape> shape;
    unwrap                     unwrapper{*this};
    const auto                 subject{unwrapper.subject_scope(
        inst, unwrapping ? mod().data_of(cond_body.back()).un.operand : to_ref(well_known::none))};

    const auto owns{
        [&](jump::kind k) { return jump_ && jump_->what == k && jump_->target == inst; }};

    // A condition that returns or breaks leaves the loop with that jump still to take
    bool       left{false};
    const auto holds{[&] -> result<bool> {
        const auto scope{comptime_scope()};
        auto       cond{analyze_body(cond_body)};
        if (!cond && cond.error() == stop::RUNTIME && (loop_flags & flags::UNROLL) != 0) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_WHILE_NONFOLDABLE_COND,
                                "`unroll while`'s condition must fold to a compile-time-known "
                                "`bool`");
        }
        const auto out{TRY(std::move(cond))};
        if (jump_) {
            left = true;
            return false;
        }
        ASSERT(out.yielded, "a compile-time condition that doesn't jump yields its value");

        if (!unwrapping) { return known_bool(*out.yielded, src); }

        // `while (x) |v|` holds while `x.branch()` continues
        const auto cond_ref{mod().data_of(cond_body.back()).un.operand};
        const auto cond_src{as_inst(cond_ref).transform([&](inst_id i) { return src_of(i); })};
        shape.emplace(TRY(unwrap{*this}.capture_shape(
            *out.yielded, unwrapping->else_capture, "while", cond_src.value_or(src), src)));
        flow.emplace(TRY(unwrap{*this}.emit_flow(cond_ref, *out.yielded, *shape, src)));
        return !flow->known->is_break;
    }};

    for (usize iterations{0};; ++iterations) {
        if (has_cond && (!do_while || iterations > 0) && !TRY(holds())) { break; }
        const auto limit{comp_.limits().unroll};
        if (iterations == limit) {
            return comp_.report(u_,
                                src,
                                sema::error::UNROLLED_LOOP_LIMIT,
                                fmt::format("A compile-time loop exceeded its unroll limit of {}; "
                                            "raise it with `@setEvalUnrollLimit`",
                                            limit));
        }

        for (const auto part : {body, cont_body}) {
            if (flow) {
                unwrap{*this}.bind_unwrapped(part,
                                             0,
                                             TRY(unwrap{*this}.payload_capture(
                                                 *unwrapping->payload_capture, *flow, *shape)));
                TRY(unwrapper.note_taken(unwrapping->payload_capture, *shape->output));
            }

            DISCARD(TRY(analyze_body(part)));

            // An unrolled body that leaves at runtime, like a `return`, ends the loop there
            if (!is_comptime() && !jump_ && terminated()) { return void_value(); }
            if (owns(jump::kind::REPEAT)) {
                jump_.reset();
            } else if (owns(jump::kind::BREAK)) {
                auto value{std::move(*jump_->value)};
                jump_.reset();
                return value;
            } else if (jump_) {
                return void_value();
            }
        }
    }

    if (left) {
        if (!owns(jump::kind::BREAK)) { return void_value(); }
        auto value{std::move(*jump_->value)};
        jump_.reset();
        return value;
    }

    if (flow && unwrapping->else_capture) {
        unwrap{*this}.bind_unwrapped(else_body, 1, unwrap{*this}.residual_capture(*flow, *shape));
    }
    if (flow) { TRY(unwrapper.note_taken(unwrapping->else_capture, *shape->residual)); }

    return run_block(inst, else_body);
}

auto analyzer::analyze_block_comptime(inst_id inst) -> result<operand> {
    auto rec{record(inst)};
    rec.skip_str();
    const auto body{rec.body_field()};
    if (is_comptime()) { return run_block(inst, body); }

    auto value{[&] {
        const auto scope{comptime_scope()};
        return run_block(inst, body);
    }()};
    // A `return` in the block returns its known value from the runtime function
    const auto& src{src_of(inst)};
    if (jump_ && jump_->what == jump::kind::RETURN && gir_fn_) {
        const auto returned{std::move(*jump_->value)};
        jump_.reset();
        if (fn_->return_type->get_kind() == types::type_kind::VOID_) {
            builder_.emit_return();
        } else {
            builder_.emit_return(TRY(as_runtime(returned, src)));
        }

        return void_value();
    }

    if (jump_) {
        jump_.reset();
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_CONTROL_FLOW,
                            "A `comptime` block runs at compile time, so it can't `break` or "
                            "`continue` a loop outside it");
    }

    return at_comptime_boundary(std::move(value), src);
}

auto analyzer::analyze_condbr_comptime(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  cond_ref{*rec.ref_field()};
    const auto  then_body{rec.body_field()};
    const auto  else_body{rec.body_field()};
    const auto  cond_src{as_inst(cond_ref).transform([&](inst_id i) { return src_of(i); })};

    auto cond{[&] {
        const auto scope{comptime_scope()};
        return reevaluate(cond_ref, cond_src.value_or(src));
    }()};
    if (!cond && cond.error() == stop::RUNTIME) {
        // Both arms are still checked, so a name either one misspells reports first
        if (!is_comptime()) {
            DISCARD(analyze_unemitted(then_body));
            DISCARD(analyze_unemitted(else_body));
            jump_.reset();
        }
        return comp_.report_runtime_need(
            u_,
            cond_src.value_or(src),
            sema::error::COMPTIME_EVALUATION_FAILED,
            "Comptime if condition could not be evaluated at compile time");
    }

    // An arm may be dead for the types and values really used, so neither is judged
    if (comp_.indexes_branches() && (!cond || is_unknown(*cond))) {
        return index_branches(then_body, else_body);
    }

    // Only the arm the condition picks is analyzed
    if (!cond) { return stdx::err{cond.error()}; }
    const bool taken{TRY(known_bool(*cond, cond_src.value_or(src)))};
    note_arm(inst, taken);
    const auto out{TRY(analyze_body(taken ? then_body : else_body))};
    if (jump_ || (!is_comptime() && terminated())) { return void_value(); }
    return out.yielded.value_or(void_value());
}

auto analyzer::index_branches(gsl::span<const inst_id> then_body,
                              gsl::span<const inst_id> else_body) -> result<operand> {
    const std::array yielded{index_unjudged(then_body), index_unjudged(else_body)};
    return unjudged_value(yielded);
}

auto analyzer::analyze_eval_branch(inst_id inst) -> result<operand> {
    auto       rec{record(inst)};
    const auto comptime_arm{rec.body_field()};
    const auto runtime_arm{rec.body_field()};
    if (is_comptime()) {
        if (comp_.folds_for_runtime()) { return comp_.needs_runtime(u_, src_of(inst)); }
        comp_.note_differs_at_runtime();
    }
    const auto out{TRY(analyze_body(is_comptime() ? comptime_arm : runtime_arm))};
    if (jump_ || (!is_comptime() && terminated())) { return void_value(); }
    return out.yielded.value_or(void_value());
}

auto analyzer::analyze_release(inst_id inst) -> result<operand> {
    auto       rec{record(inst)};
    const auto body{rec.body_field()};
    if (is_comptime()) {
        const bool gone{std::ranges::any_of(body, [&](inst_id i) {
            const auto t{mod().tag_of(i)};
            const bool hands_on{t == tag::field_call || t == tag::await_future};
            const auto taken{t == tag::move ? as_inst(mod().data_of(i).un.operand)
                             : hands_on     ? as_inst(*record(i).ref_field())
                                            : stdx::none};
            return taken && moved_.contains(*taken);
        })};
        if (!gone) { TRY(analyze_body(body)); }
        return void_value();
    }

    const auto release{new_segment()};
    const auto after{new_segment()};
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    releases_[inst].emplace_back(&builder_.emit_cond_goto(
        constant(comp_.constants().intern(true, bool_type), bool_type), release, after));
    switch_to(release);
    {
        const auto branch{runtime_branch()};
        TRY(analyze_body(body));
    }
    if (!terminated()) { emit_goto(after); }
    switch_to(after);
    return void_value();
}

auto analyzer::skip_release(inst_id inst) -> void {
    const auto found{releases_.find(inst)};
    if (found == releases_.end()) { return; }
    auto& bool_type{builtin(types::type_kind::BOOL)};
    for (const auto branch : found->second) {
        branch->operands.front() = constant(comp_.constants().intern(false, bool_type), bool_type);
    }
}

auto analyzer::analyze_unreachable(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    if (is_comptime()) {
        return comp_.report(u_,
                            src,
                            sema::error::UNREACHABLE_CODE_REACHED,
                            std::string{gir::checks::REACHED_UNREACHABLE});
    }

    // With safety checks, reaching it panics
    if (runtime_safety()) {
        TRY(emit_panic(gir::checks::REACHED_UNREACHABLE, src));
    } else {
        builder_.emit_unreachable();
    }

    return comp_.constants().intern(ip::undefined_value{}, builtin(types::type_kind::NORETURN));
}

} // namespace ghoti::sema::analysis
