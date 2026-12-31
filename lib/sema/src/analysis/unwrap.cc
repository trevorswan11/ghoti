#include "unwrap.hh"

#include <string>
#include <string_view>
#include <tuple>
#include <utility>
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

#include "ast/expression.hh"
#include "ast/id.hh"
#include "calls.hh"
#include "conversions.hh"
#include "drops.hh"
#include "generators.hh"
#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "match.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/pattern.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "synthesized.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto unref(types::type& t) -> types::type& {
    if (t.get_kind() == types::type_kind::REFERENCE) { return *types::pointee_of(t); }
    return t;
}

} // namespace

auto unwrap::prelude_impl(types::type& target, std::string_view name, const source& src)
    -> result<stdx::option<impl_instance&>> {
    const auto iface{TRY(a_.comp_.prelude_type(name, a_.u_, src))};
    const auto found{TRY(a_.comp_.impls_of(target, *iface))};
    if (found.empty()) { return stdx::option<impl_instance&>{}; }
    return stdx::option<impl_instance&>{*found.front()};
}

auto unwrap::associated_type(impl_instance& applied, std::string_view name, const source& src)
    -> result<stdx::option<types::type&>> {
    const auto member{TRY(comp::impls{a_.comp_}.impl_member(applied, name, src))};
    if (!member) { return stdx::option<types::type&>{}; }
    const auto index{member->as_opt<ip::index>()};
    if (!index || !a_.comp_.constants().is_type(*index)) { return stdx::option<types::type&>{}; }
    return stdx::option<types::type&>{a_.comp_.constants().type_at(*index)};
}

auto unwrap::call_impl_method(impl_instance&       applied,
                              std::string_view     name,
                              std::vector<operand> args,
                              const source&        src) -> result<operand> {
    const auto member{TRY(comp::impls{a_.comp_}.impl_member(applied, name, src))};
    if (member) {
        if (const auto fn{member->as_opt<function_ref>()}) {
            return calls{a_}.call_with(*fn->fn, std::move(args), src, false);
        }

        if (const auto generic{member->as_opt<generic_ref>()}) {
            std::vector<call_arg> values;
            values.reserve(args.size());
            for (auto& arg : args) { values.emplace_back(call_arg{.value = std::move(arg)}); }
            return a_.call_generic(*generic->fn, std::move(values), src, src);
        }
    }

    // A use can reach an impl missing the method before its conformance check, which reports it
    return stdx::err{stop::POISON};
}

auto unwrap::is_rewrappable(types::type& type, const source& src) -> result<bool> {
    return TRY(prelude_impl(unref(type), "Rewrappable", src)).has_value();
}

auto unwrap::is_unwrappable(types::type& type, const source& src) -> result<bool> {
    return TRY(unwrap_shape_of(type, src)).has_value();
}

auto unwrap::unwrap_shape_of(types::type& operand_type, const source& src)
    -> result<stdx::option<unwrap_shape>> {
    auto&      target{unref(operand_type)};
    const auto applied{TRY(prelude_impl(target, "Unwrappable", src))};
    if (!applied) { return stdx::option<unwrap_shape>{}; }

    const auto output{TRY(associated_type(*applied, "Output", src))};
    const auto residual{TRY(associated_type(*applied, "Residual", src))};
    if (!output || !residual) { return stdx::option<unwrap_shape>{}; }
    return stdx::option<unwrap_shape>{
        unwrap_shape{.applied = &*applied, .output = &*output, .residual = &*residual}};
}

auto unwrap::output_of(types::type& type, const source& src) -> result<stdx::option<types::type&>> {
    const auto shape{TRY(unwrap_shape_of(type, src))};
    return shape ? stdx::option<types::type&>{*shape->output} : stdx::none;
}

auto unwrap::conversion_from(types::type& source_type, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto made{TRY(a_.comp_.prelude_decl("From", a_.u_, src))};
    const auto ctor{made.as_opt<generic_ref>()};
    ASSERT(ctor, "`builtin.From` is a type constructor");
    const auto scope{a_.comptime_scope()};
    const auto outer{std::exchange(a_.calling_, stdx::none)};
    const auto restore{gsl::finally([&] { a_.calling_ = outer; })};
    const auto iface{TRY(a_.call_generic(
        *ctor->fn, {call_arg{.value = operand{a_.interned_type(source_type)}}}, src, src))};
    return a_.denoted_type(iface, src);
}

auto unwrap::emit_flow(ref                 operand_ref,
                       const operand&      op,
                       const unwrap_shape& shape,
                       const source&       src) -> result<flow_result> {
    auto& ctx{a_.comp_.ctx()};
    auto& operand_type{a_.type_of(op)};
    auto& target{unref(operand_type)};

    // A value holding types, like `Option(type)`, only branches at compile time
    if (a_.is_comptime() || holds_types(target) || types::only_at_comptime(target)) {
        return comptime_flow(operand_ref, op, shape, src);
    }

    // `branch` only reads its operand, so a `mut?` reference to it is enough
    gir::value address;
    bool       is_const{true};
    bool       is_poly{false};
    if (operand_type.get_kind() == types::type_kind::REFERENCE) {
        address  = TRY(a_.as_runtime(op, src));
        is_const = operand_type.is_constant();
        is_poly  = operand_type.is_poly();
    } else {
        const auto storage{TRY(a_.address_of(operand_ref, src))};
        address  = storage.address;
        is_const = !storage.is_mutable;
    }

    auto&                self_ref{ctx.get_reference(types::mut::POLY, target)};
    std::vector<operand> args;
    args.emplace_back(gir::value{address.data, self_ref});
    const auto branched{TRY(call_impl_method(*shape.applied, "branch", std::move(args), src))};
    const auto flow{TRY(a_.as_runtime(branched, src))};
    auto&      flow_type{*flow.type};
    const auto slot{a_.spill(flow, flow_type, false).address};

    return flow_result{
        .slot     = slot,
        .is_break = a_.is_active_variant(slot, FLOW_BREAK),
        .is_const = is_const,
        .is_poly  = is_poly,
    };
}

auto unwrap::flow_output(const flow_result& flow, const unwrap_shape& shape) -> gir::value {
    auto&      out_ref{a_.comp_.ctx().get_reference(types::mut::POLY, *shape.output)};
    const auto out_address{
        a_.builder_.emit_load(a_.union_payload(flow.slot, FLOW_CONTINUE, out_ref), out_ref)};
    return gir::value{a_.builder_.emit_load(gir::value{out_address, out_ref}, *shape.output),
                      *shape.output};
}

auto unwrap::propagation_for(const operand& op, const unwrap_shape& shape, const source& src)
    -> result<propagation> {
    const auto& ctx{a_.comp_.ctx()};
    if (!a_.fn_) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNWRAP_OUTSIDE_FUNCTION,
                               "the '?' operator can only be used inside a function");
    }

    if (a_.in_default_ || a_.fn_->fills) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                               "'?' in a default would return from the function before it starts; "
                               "unwrap it with `!` or `unwrap_or`, or have the caller pass it");
    }

    if (a_.fn_->infers_return) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                               "the '?' operator requires the enclosing function's return type to "
                               "be written explicitly rather than inferred with 'auto'");
    }

    const auto& operand_type{a_.type_of(op)};
    // A generator's `?` rebuilds the residual as an item, which it yields last
    const bool  yields_items{a_.generating_ && a_.generating_->kind != frame_kind::ASYNC};
    auto&       ret{yields_items ? *a_.generating_->yields : unref(*a_.fn_->return_type)};
    const auto& named{yields_items ? ret : *a_.fn_->return_type};
    const auto  rewrap{TRY(prelude_impl(ret, "Rewrappable", src))};

    // A `test` block has no result to rebuild, so a residual there fails the test, like Zig's `try`
    if (!rewrap && a_.fn_->is_test) {
        return propagation{
            .flow         = {},
            .shape        = shape,
            .rewrap       = stdx::none,
            .from         = shape.residual,
            .rewrapped    = {},
            .test_failure = fmt::format("'?' found the residual of a '{}'",
                                        ctx.type_display_name(operand_type)),
        };
    }
    if (!rewrap) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
            fmt::format("the '?' operator propagates a '{}' residual ('{}') but '{}' does not "
                        "implement '{}'",
                        ctx.type_display_name(operand_type),
                        ctx.type_display_name(*shape.residual),
                        ctx.type_display_name(named),
                        sema::builtin_display_name(*a_.u_.source, "Rewrappable")));
    }

    // `from_residual`'s parameter names what it rebuilds from, else the impl's `From`
    stdx::option<types::type&> from;
    if (const auto member{TRY(comp::impls{a_.comp_}.impl_member(*rewrap, "from_residual", src))}) {
        if (const auto fn{member->as_opt<function_ref>()}; fn && !fn->fn->params.empty()) {
            from.emplace(*fn->fn->params.front());
        }
    }

    if (!from) { from = TRY(associated_type(*rewrap, "Residual", src)); }
    // An impl without a `From` type is reported by its conformance check
    if (!from) { return stdx::err{stop::POISON}; }

    // What converts with nothing written does so here too, so a `From` runs only where it has to
    auto&                        residual{*shape.residual};
    const bool                   becomes{types::is_same_unqualified(residual, *from) ||
                                         TRY(comp::conversions{a_.comp_}.coerces(residual, *from))};
    stdx::option<impl_instance&> converts;
    if (!becomes) {
        auto& iface{*TRY(conversion_from(residual, src))};
        converts = TRY(comp::impls{a_.comp_}.impl_for(*from, iface));
    }
    if (!becomes && !converts) {
        std::string reason;
        if (const auto why{types::cast_rejection_reason(
                residual, *from, a_.comp_.ptr_bits(), ctx.user_type_names)}) {
            reason = fmt::format(" ({})", *why);
        }

        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
            fmt::format("the '?' operator propagates a '{}' residual ('{}'), which '{}' is not "
                        "rebuildable from{}; implement `{}({}) for {}`",
                        ctx.type_display_name(operand_type),
                        ctx.type_display_name(residual),
                        ctx.type_display_name(named),
                        reason,
                        sema::builtin_display_name(*a_.u_.source, "From"),
                        ctx.type_display_name(residual),
                        ctx.type_display_name(*from)));
    }

    return propagation{.flow      = {},
                       .shape     = shape,
                       .rewrap    = *rewrap,
                       .from      = from.raw(),
                       .converts  = converts,
                       .rewrapped = {}};
}

auto unwrap::analyze_unwrap(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  op{TRY(a_.resolve_value(operand_ref, src))};

    // `.name(args)?` waits for the payload type whose member it calls
    if (const auto call{op.as_opt<implicit_call>()}) {
        return implicit_unwrap{.inst = inst, .call = call->inst};
    }
    // One of a call that left arguments out waits for the type unwrapping it gives
    if (const auto cast{op.as_opt<cast_ref>()}; cast && cast->waiting) {
        return cast_ref{.inst = inst, .waiting = cast->waiting};
    }
    return unwrap_value(inst, TRY(a_.settled(op, src, as_inst(operand_ref))));
}

auto unwrap::unwrap_value(inst_id inst, const operand& op) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  kind{static_cast<unwrap_kind>(rec.u32_field())};
    const auto  failure{rec.body_field()};
    const bool  propagates{kind == unwrap_kind::PROPAGATE};
    auto&       operand_type{a_.type_of(op)};
    if (operand_type.is_poison()) { return stdx::err{stop::POISON}; }

    const auto& ctx{a_.comp_.ctx()};
    const auto  shape{TRY(unwrap_shape_of(operand_type, src))};
    if (!shape) {
        // A two-field tagged union is likely meant to unwrap
        std::string note;
        if (const auto un{unref(operand_type).get_data().as_opt<types::union_t>()};
            un && !un->is_untagged && un->fields.size() == 2) {
            note = fmt::format("; add 'impl {} for {}'",
                               sema::builtin_display_name(*a_.u_.source, "Unwrappable"),
                               ctx.type_display_name(operand_type));
        }

        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::UNWRAP_ON_NON_RESULT,
                               fmt::format("the postfix '{}' operator expects a type implementing "
                                           "'{}'; '{}' does not implement it{}",
                                           propagates ? "?" : "!",
                                           sema::builtin_display_name(*a_.u_.source, "Unwrappable"),
                                           ctx.type_display_name(operand_type),
                                           note));
    }

    if (const auto made{as_inst(operand_ref)};
        made && drops{a_}.makes_own(*made) && TRY(drops{a_}.needed(*shape->output))) {
        TRY(check_taken_whole(operand_type, *shape->output, src));
    }
    // An error with no values is never found, so nothing has to take it
    const bool                never{shape->residual->get_kind() == types::type_kind::NORETURN};
    stdx::option<propagation> propagated;
    if (propagates && !never) {
        propagated.emplace(TRY(propagation_for(op, *shape, src)));
        // Only the prelude's types give an error of their own up, and a test only reports it
        const auto owner{a_.comp_.nominal_of(operand_type)};
        if (owner && a_.comp_.is_prelude_source(*owner->owner) && !propagated->test_failure &&
            TRY(drops{a_}.needed(*shape->residual))) {
            a_.residuals_taken_.insert(inst);
        }
    }
    const auto flow{TRY(emit_flow(operand_ref, op, *shape, src))};

    // At compile time the `continue` payload is a reference to the result, and `void` has one value
    if (flow.known && !flow.known->is_break) {
        if (shape->output->get_kind() == types::type_kind::VOID_) { return a_.void_value(); }
        const auto referent{flow.known->payload
                                ? TRY(a_.comptime_referent(operand{*flow.known->payload}, src))
                                : stdx::none};
        if (!referent) { return a_.comp_.needs_runtime(a_.u_, src); }
        return operand{*referent};
    }

    if (flow.known && propagated) {
        propagated->flow = flow;
        a_.propagations_.emplace_back(std::move(*propagated));
        const auto out{a_.analyze_body(failure)};
        a_.propagations_.pop_back();
        DISCARD(TRY(out));
        return a_.void_value();
    }

    if (flow.known) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               std::string{shape->residual->get_kind() == types::type_kind::VOID_
                                               ? gir::checks::EMPTY_OPTIONAL
                                               : gir::checks::ERRORED_RESULT});
    }

    const auto payload_seg{a_.new_segment()};
    const auto diverge_seg{a_.new_segment()};
    a_.builder_.emit_cond_goto(flow.is_break, diverge_seg, payload_seg);

    a_.switch_to(diverge_seg);
    if (propagated) {
        propagated->flow = flow;
        a_.propagations_.emplace_back(std::move(*propagated));
        const auto out{a_.analyze_body(failure)};
        a_.propagations_.pop_back();
        DISCARD(TRY(out));
    } else if (never) {
        a_.builder_.emit_unreachable();
    } else {
        TRY(a_.emit_panic(shape->residual->get_kind() == types::type_kind::VOID_
                              ? gir::checks::EMPTY_OPTIONAL
                              : gir::checks::ERRORED_RESULT,
                          src));
    }

    a_.switch_to(payload_seg);
    return flow_output(flow, *shape);
}

auto unwrap::comptime_flow(ref                 operand_ref,
                           const operand&      op,
                           const unwrap_shape& shape,
                           const source&       src) -> result<flow_result> {
    auto&       ctx{a_.comp_.ctx()};
    const auto& pool{a_.comp_.constants()};
    auto&       operand_type{a_.type_of(op)};
    auto&       target{unref(operand_type)};

    // A `let mut` is the memory `branch` sees, so a capture by reference writes into it
    stdx::option<comptime_place> place;
    bool                         is_const{true};
    if (operand_type.get_kind() == types::type_kind::REFERENCE) {
        place    = TRY(a_.memory_place(op, src));
        is_const = operand_type.is_constant();
    } else if (auto inst{as_inst(operand_ref)}) {
        if (a_.mod().tag_of(*inst) == tag::load) {
            inst = as_inst(a_.mod().data_of(*inst).un.operand);
        }
        if (const auto found{inst ? a_.values_.find(*inst) : a_.values_.end()};
            found != a_.values_.end()) {
            if (const auto held{found->second.as_opt<comptime_place>()}) {
                place    = *held;
                is_const = false;
            }
        }
        // A field read is of the memory its place is, which writes reach as far as it lets them
        if (inst && a_.mod().tag_of(*inst) == tag::field_val && a_.is_comptime()) {
            auto       rec{a_.record(*inst)};
            const auto object{*rec.ref_field()};
            const auto name{rec.str_field()};
            const auto field{TRY(a_.field_ptr(*inst, object, name, false, src))};
            if (const auto held{field.as_opt<comptime_place>()}) {
                place = *held;
                const auto through{a_.type_held(object)};
                is_const = (through && types::pointee_of(*through) && through->is_constant()) ||
                           !TRY(a_.writable_place(object, field, src));
            }
        }
    }

    if (!place) {
        const auto read{TRY(a_.read_through_reference(op, src))};
        const auto known{TRY(a_.require_comptime(read, src))};
        place = a_.comp_.new_alloc({
            .type                = target,
            .contents            = {.whole = known, .parts = {}},
            .frame               = a_.frame_,
            .runtime_depth       = a_.absolute_runtime_depth(),
            .keeps_comptime_type = false,
        });
    }

    auto&                self_ref{ctx.get_reference(types::mut::POLY, target)};
    std::vector<operand> args;
    args.emplace_back(a_.memory_address(*place, self_ref));
    const auto branched{TRY(call_impl_method(*shape.applied, "branch", std::move(args), src))};
    const auto flow{a_.comptime_value(branched)};
    const auto un{flow ? known_as<ip::union_value>(pool, *flow) : stdx::none};
    if (!un) { return a_.comp_.needs_runtime(a_.u_, src); }

    return flow_result{
        .slot     = {},
        .is_break = {},
        .is_const = is_const,
        .is_poly  = operand_type.is_poly(),
        .known    = known_flow{.is_break = un->active_field != "continue",
                               .payload  = un->payload.empty()
                                               ? stdx::none
                                               : stdx::option<ip::index>{un->payload.front()}},
    };
}

auto unwrap::bind_unwrapped(gsl::span<const inst_id> body, u32 slot, const operand& value) -> void {
    for (const auto i : body) {
        if (a_.mod().tag_of(i) != tag::bind) { continue; }
        record_reader b{a_.record(i)};
        b.skip_str();
        if (b.u32_field() == slot) { a_.values_.insert_or_assign(i, value); }
    }
}

auto unwrap::note_taken(const stdx::option<ast::capture_t>& capture, types::type& captured)
    -> result<void> {
    if (a_.subject_scopes_.empty()) { return {}; }
    const auto& tree{a_.u_.source->ast};
    // `|_|` keeps nothing, so what it stands for stays with the value tested
    const bool named{capture && tree.get_as_opt<ast::identifier_expr>(capture->payload)};
    const bool taken{named && capture->modifier.is_value() && TRY(drops{a_}.needed(captured))};
    const bool left{!taken && TRY(comp::drops{a_.comp_}.must_release(captured, !a_.is_comptime()))};
    for (auto& subject : a_.subject_scopes_.back().subjects) {
        subject.taken.clear();
        subject.let_go = left ? stdx::option<const types::type&>{captured} : stdx::none;
        const auto held{taken && a_.temps_.contains(subject.value) ? a_.values_.find(subject.value)
                                                                   : a_.values_.end()};
        if (held == a_.values_.end()) { continue; }
        TRY(check_taken_whole(a_.type_of(held->second), captured, a_.src_of(subject.value)));
        if (taken) { subject.taken.emplace_back(); }
    }
    return {};
}

auto unwrap::check_taken_whole(types::type& type, const types::type& taken, const source& src)
    -> result<void> {
    if (types::pointee_of(type) || !TRY(drops{a_}.needed(type))) { return {}; }
    const auto& ctx{a_.comp_.ctx()};
    const auto  un{type.get_data().as_opt<types::union_t>()};
    const auto  st{type.get_data().as_opt<types::struct_t>()};
    const auto  is_taken{
        [&](const auto& field) { return field && types::is_same_unqualified(*field, taken); }};
    // A union's variant has nothing beside it, nor has a struct's only part with something to drop
    if (!ctx.drop_impl_types.contains(&type)) {
        if (un && std::ranges::any_of(un->fields, is_taken)) { return {}; }
        const auto owns{
            [&](const auto& field) { return field && types::needs_drop(ctx.drop_types, *field); }};
        if (st && std::ranges::count_if(st->fields, owns) == 1 &&
            is_taken(*std::ranges::find_if(st->fields, owns))) {
            return {};
        }
    }
    return a_.comp_.report(
        a_.u_,
        src,
        sema::error::ILLEGAL_MOVE,
        fmt::format("Unwrapping this '{}' would take a '{}' out of it, and nothing would drop what "
                    "else it holds; keep it in a local and unwrap a reference to it",
                    ctx.type_display_name(type),
                    ctx.type_display_name(taken)));
}

auto unwrap::payload_capture(const ast::capture_t& capture,
                             const flow_result&    flow,
                             const unwrap_shape&   shape) -> result<operand> {
    auto&                             output{*shape.output};
    const sema::pattern::capture_site site{
        .capture = capture, .value_type = output, .place_is_const = flow.is_const};
    auto& cap_type{*TRY(match{a_}.capture_type(
        site, {.is_const = flow.is_const, .is_addressable = true, .is_poly = flow.is_poly}))};
    if (flow.known) { return known_capture(capture, flow, cap_type); }

    // The `continue` payload is a reference to the output inside the operand
    auto&      out_ref{a_.comp_.ctx().get_reference(types::mut::POLY, output)};
    const auto out_address{
        a_.builder_.emit_load(a_.union_payload(flow.slot, FLOW_CONTINUE, out_ref), out_ref)};
    const gir::value slot{a_.builder_.emit_alloca(cap_type), cap_type};
    if (capture.modifier.is_value()) {
        const auto copied{a_.builder_.emit_load(gir::value{out_address, out_ref}, output)};
        a_.builder_.emit_store(slot, gir::value{copied, output}).is_initializer = true;
    } else {
        a_.builder_.emit_store(slot, gir::value{out_address, cap_type}).is_initializer = true;
    }

    return operand{slot_value{.address = slot, .type = &cap_type}};
}

auto unwrap::known_capture(const ast::capture_t& capture,
                           const flow_result&    flow,
                           types::type&          cap_type) -> result<operand> {
    const source src{*capture.payload};
    const auto   payload{flow.known->payload ? operand{*flow.known->payload} : a_.void_value()};
    if (capture.modifier.is_value()) {
        const auto referent{TRY(a_.comptime_referent(payload, src))};
        if (!referent) { return a_.comp_.needs_runtime(a_.u_, src); }
        return operand{*referent};
    }

    // A capture by reference is the payload's address, at the capture's type
    if (const auto at{TRY(a_.memory_place(payload, src))}) {
        return operand{a_.memory_address(*at, cap_type)};
    }
    auto&      pool{a_.comp_.constants()};
    const auto known{a_.comptime_value(payload)};
    const auto address{known && !pool.is_type(*known) ? known_as<ip::address_value>(pool, *known)
                                                      : stdx::none};
    if (!address) { return a_.comp_.needs_runtime(a_.u_, src); }
    return operand{pool.intern(ip::address_value{*address}, cap_type)};
}

auto unwrap::residual_capture(const flow_result& flow, const unwrap_shape& shape) -> operand {
    if (flow.known) {
        return flow.known->payload ? operand{*flow.known->payload} : a_.void_value();
    }

    auto&      residual{*shape.residual};
    const auto loaded{
        a_.builder_.emit_load(a_.union_payload(flow.slot, FLOW_BREAK, residual), residual)};
    const gir::value slot{a_.builder_.emit_alloca(residual), residual};
    a_.builder_.emit_store(slot, gir::value{loaded, residual}).is_initializer = true;
    return operand{slot_value{.address = slot, .type = &residual}};
}

auto unwrap::capture_shape(const operand&                      op,
                           const stdx::option<ast::capture_t>& residual,
                           std::string_view                    construct,
                           const source&                       cond_src,
                           const source&                       src) -> result<unwrap_shape> {
    ASSERT(!analyzer::waits_for_type(op), "a condition is settled before it is unwrapped");
    auto& operand_type{a_.type_of(op)};
    if (operand_type.is_poison()) { return stdx::err{stop::POISON}; }

    const auto& ctx{a_.comp_.ctx()};
    const auto  shape{TRY(unwrap_shape_of(operand_type, src))};
    if (!shape) {
        return a_.comp_.report(a_.u_,
                               cond_src,
                               sema::error::ILLEGAL_UNWRAP_CAPTURE,
                               fmt::format("A capture on `{}` needs a condition that implements "
                                           "'{}'; '{}' does not",
                                           construct,
                                           sema::builtin_display_name(*a_.u_.source, "Unwrappable"),
                                           ctx.type_display_name(operand_type)));
    }

    if (!residual) { return *shape; }
    const source residual_src{*residual->payload};
    if (shape->residual->get_kind() == types::type_kind::VOID_) {
        return a_.comp_.report(a_.u_,
                               residual_src,
                               sema::error::ILLEGAL_UNWRAP_CAPTURE,
                               fmt::format("'{}' carries nothing when it doesn't unwrap, so its "
                                           "`else` has no value to capture",
                                           ctx.type_display_name(operand_type)));
    }

    if (!residual->modifier.is_value()) {
        return a_.comp_.report(
            a_.u_,
            residual_src,
            sema::error::ILLEGAL_UNWRAP_CAPTURE,
            "An `else` capture is the residual itself, so it takes no `&` or `^` "
            "modifier");
    }

    return *shape;
}

auto unwrap::analyze_unwrap_branch(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  cond_ref{*rec.ref_field()};
    const auto  then_body{rec.body_field()};
    const auto  else_body{rec.body_field()};
    const auto& node{a_.u_.source->ast.get_as<ast::if_expr>(*src.as_opt<ast::node_id>())};
    const auto  cond_src{as_inst(cond_ref).transform([&](inst_id i) { return a_.src_of(i); })};

    // `if comptime (x) |v|` branches while compiling, so what it unwraps is known there too
    const auto not_known{[&] {
        return a_.comp_.report_runtime_need(
            a_.u_,
            cond_src.value_or(src),
            sema::error::COMPTIME_EVALUATION_FAILED,
            "Comptime if condition could not be evaluated at compile time");
    }};
    const auto resolved{TRY([&] -> result<operand> {
        if (!node.comptime_condition) { return a_.resolve_value(cond_ref, src); }
        auto known{[&] -> result<operand> {
            const auto scope{a_.comptime_scope()};
            const auto value{TRY(a_.reevaluate(cond_ref, cond_src.value_or(src)))};
            return a_.settled(value, cond_src.value_or(src), as_inst(cond_ref));
        }()};
        if (!known && known.error() == stop::RUNTIME) { return not_known(); }
        return known;
    }())};
    const auto op{TRY(a_.settled(resolved, cond_src.value_or(src), as_inst(cond_ref)))};
    const auto shape{TRY(capture_shape(op, node.else_capture, "if", cond_src.value_or(src), src))};
    const auto flow{TRY([&] -> result<flow_result> {
        if (!node.comptime_condition) { return emit_flow(cond_ref, op, shape, src); }
        auto known{[&] {
            const auto scope{a_.comptime_scope()};
            return comptime_flow(cond_ref, op, shape, src);
        }()};
        if (!known && known.error() == stop::RUNTIME) { return not_known(); }
        return known;
    }())};

    // At compile time only the arm `branch` picks is analyzed
    if (flow.known) {
        const bool taken{!flow.known->is_break};
        const auto body{taken ? then_body : else_body};
        if (taken) {
            bind_unwrapped(body, 0, TRY(payload_capture(*node.payload_capture, flow, shape)));
        } else if (node.else_capture) {
            bind_unwrapped(body, 1, residual_capture(flow, shape));
        }

        const auto tested{subject_scope(inst, cond_ref)};
        TRY(note_taken(taken ? node.payload_capture : node.else_capture,
                       taken ? *shape.output : *shape.residual));
        const auto out{TRY(a_.analyze_body(body))};
        if (a_.jump_) { return a_.void_value(); }
        return out.yielded.value_or(a_.void_value());
    }

    const auto then_seg{a_.new_segment()};
    const auto else_seg{a_.new_segment()};
    const auto merge{a_.new_segment()};
    a_.builder_.emit_cond_goto(flow.is_break, else_seg, then_seg);

    std::vector<incoming> arrivals;
    const auto            branch{a_.runtime_branch()};
    const auto            tested{subject_scope(inst, cond_ref)};
    for (const auto& [seg, body, is_payload] :
         {std::tuple{then_seg, then_body, true}, std::tuple{else_seg, else_body, false}}) {
        a_.switch_to(seg);
        if (is_payload) {
            const auto captured{TRY(payload_capture(*node.payload_capture, flow, shape))};
            bind_unwrapped(body, 0, captured);
        } else if (node.else_capture) {
            bind_unwrapped(body, 1, residual_capture(flow, shape));
        }

        TRY(note_taken(is_payload ? node.payload_capture : node.else_capture,
                       is_payload ? *shape.output : *shape.residual));
        const auto out{TRY(a_.analyze_body(body))};
        if (out.yielded && !a_.terminated()) {
            arrivals.emplace_back<incoming>(
                {.seg = a_.builder_.get_segment()->get_id(), .value = *out.yielded, .src = src});
            a_.emit_goto(merge);
        }
    }

    return a_.finish_merge(arrivals, merge, src);
}

auto unwrap::analyze_residual(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    ASSERT(!a_.propagations_.empty(), "AstGen only places a residual inside a `?`");
    auto& p{a_.propagations_.back()};
    auto& residual_type{*p.shape.residual};

    operand residual{a_.void_value()};
    if (p.flow.known) {
        residual = residual_capture(p.flow, p.shape);
    } else if (residual_type.get_kind() != types::type_kind::VOID_) {
        residual =
            gir::value{a_.builder_.emit_load(
                           a_.union_payload(p.flow.slot, FLOW_BREAK, residual_type), residual_type),
                       residual_type};
    }

    auto& from{*p.from};
    if (p.converts) {
        // What the converted failure borrows goes by the signature of what converts it
        const auto by{TRY(comp::impls{a_.comp_}.impl_member(*p.converts, "from", src))};
        const auto fn{by ? by->as_opt<function_ref>() : stdx::none};
        if (fn) { a_.converted_by_.insert_or_assign(inst, fn->fn); }
    }
    const auto given{p.converts ? TRY(call_impl_method(*p.converts, "from", {residual}, src))
                                : residual};
    const auto converted{TRY(a_.coerce_to(given, from, src, {.what = use_site::kind::RETURN}))};

    // An errdefer reads the residual from its own slot
    operand kept{a_.void_value()};
    if (p.flow.known) {
        kept = converted;
    } else if (from.get_kind() != types::type_kind::VOID_) {
        const auto slot{a_.spill(TRY(a_.as_runtime(converted, src)), from, false)};
        kept = slot_value{.address = slot.address, .type = &from};
    }

    // A failed test has nothing to rebuild, and names a residual it knows
    if (p.test_failure) {
        if (const auto known{a_.comptime_value(residual)}; known && a_.is_comptime()) {
            *p.test_failure += fmt::format(": {}", a_.comp_.display_value(*known));
        }
        p.rewrapped.emplace(a_.void_value());
        return kept;
    }

    std::vector<operand> args;
    args.emplace_back(converted);
    p.rewrapped.emplace(TRY(call_impl_method(*p.rewrap, "from_residual", std::move(args), src)));
    return kept;
}

auto unwrap::returned_variant(ref value, types::type& type) -> stdx::option<ip::index> {
    const auto inst{as_inst(value)};
    if (!inst) { return stdx::none; }

    // Only what is written counts, since a compile-time run knows the value of its one path
    const auto& m{a_.mod()};
    if (m.tag_of(*inst) == tag::decl_val) {
        const auto held{a_.values_.find(*inst)};
        const auto known{held != a_.values_.end() ? a_.comptime_value(held->second) : stdx::none};
        const bool same{known && types::is_same_unqualified(a_.type_of(operand{*known}), type)};
        return same ? known : stdx::none;
    }

    // `.name`, `.name(payload)` and `.{ .name = payload }` say which variant they make
    stdx::option<std::string_view> name;
    if (m.tag_of(*inst) == tag::implicit_access) {
        name = m.string(m.data_of(*inst).str);
    } else if (m.tag_of(*inst) == tag::call) {
        const auto callee{as_inst(*a_.record(*inst).ref_field())};
        if (callee && m.tag_of(*callee) == tag::implicit_access) {
            name = m.string(m.data_of(*callee).str);
        }
    } else if (m.tag_of(*inst) == tag::init_struct) {
        auto rec{a_.record(*inst)};
        rec.skip_ref();
        if (rec.count() == 1) { name = rec.str_field(); }
    }

    const auto un{type.get_data().as_opt<types::union_t>()};
    if (!name || !un || un->is_untagged) { return stdx::none; }
    const auto at{std::ranges::find(un->field_names, *name)};
    if (at == un->field_names.end()) { return stdx::none; }

    auto&                  pool{a_.comp_.constants()};
    std::vector<ip::index> payload;
    const auto             field{un->type_at_opt(static_cast<usize>(at - un->field_names.begin()))};
    if (field && field->get_kind() != types::type_kind::VOID_) {
        payload.emplace_back(pool.intern(ip::undefined_value{}, *field));
    }
    return pool.intern(
        ip::union_value{.active_field = std::string{*name}, .payload = std::move(payload)}, type);
}

auto unwrap::known_failure(ref                 returned,
                           types::type&        type,
                           const unwrap_shape& shape,
                           const source&       src) -> result<stdx::option<bool>> {
    const auto kept{as_inst(returned)};
    if (!kept || a_.mod().tag_of(*kept) != tag::ret_value) { return stdx::option<bool>{}; }
    const auto value{a_.mod().data_of(*kept).un.operand};

    // A plain success value was wrapped in the return type
    const auto inst{as_inst(value)};
    const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
    if (held != a_.values_.end()) {
        const auto& from{a_.type_of(held->second)};
        const auto  applied{TRY(prelude_impl(type, "Wrappable", src))};
        const auto  output{applied ? TRY(associated_type(*applied, "Output", src)) : stdx::none};
        if (output && !types::is_same_unqualified(from, type) &&
            (types::is_same_unqualified(from, *output) ||
             types::is_comptime_numeric(from.get_kind()))) {
            return stdx::option<bool>{false};
        }
    }

    const auto variant{returned_variant(value, type)};
    if (!variant) { return stdx::option<bool>{}; }

    // A `branch` that reads the undefined payload fails here, so only running it can tell
    const auto before{a_.comp_.speculate()};
    const auto restore{gsl::finally([&] { a_.comp_.abandon(before); })};
    const auto scope{a_.comptime_scope()};
    const auto flow{comptime_flow(ref{}, operand{*variant}, shape, src)};
    if (!flow || !flow->known) { return stdx::option<bool>{}; }
    return stdx::option<bool>{flow->known->is_break};
}

auto unwrap::known_failure(inst_id inst) -> stdx::option<bool> {
    if (!a_.fn_) { return stdx::none; }
    const auto  returned{a_.mod().data_of(inst).un.operand};
    const auto  kept{as_inst(returned)};
    const auto  held{kept ? a_.values_.find(*kept) : a_.values_.end()};
    const bool  reached{held != a_.values_.end()};
    const bool  inferred{a_.fn_->return_type->get_kind() == types::type_kind::AUTO};
    const auto& src{a_.src_of(inst)};
    if (inferred && !reached) { return false; }
    auto&      type{inferred ? a_.type_of(held->second) : *a_.fn_->return_type};
    const auto shape{unwrap_shape_of(type, src)};
    if (!shape || !*shape) { return stdx::none; }
    const auto known{known_failure(returned, type, **shape, src)};

    // A compile-time run that never got there has no type to tell a wrapped success by
    if (known && !*known && !reached) { return false; }
    return known ? *known : stdx::none;
}

auto unwrap::analyze_ret_failure(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    if (!a_.fn_) { return a_.return_outside_function(src); }
    const auto operand_ref{a_.mod().data_of(inst).un.operand};
    const auto value{TRY(a_.resolve_value(operand_ref, src))};

    // A written return type was checked with its declaration, but an inferred one is known here
    auto&      returned{a_.fn_->return_type->get_kind() == types::type_kind::AUTO
                            ? a_.type_of(value)
                            : *a_.fn_->return_type};
    const auto shape{TRY(unwrap_shape_of(returned, src))};
    if (!shape) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ERRDEFER_IN_INFALLIBLE_FN,
            fmt::format("errdefer can only be used in a function returning a "
                        "fallible type, but '{}' does not implement "
                        "'{}'",
                        a_.comp_.ctx().type_display_name(returned),
                        sema::builtin_display_name(*a_.u_.source, "Unwrappable")));
    }

    const auto flow{TRY(emit_flow(operand_ref, value, *shape, src))};
    const auto fails{flow.known ? stdx::option<bool>{}
                                : TRY(known_failure(operand_ref, returned, *shape, src))};
    a_.failures_.insert_or_assign(inst,
                                  returned_failure{.flow = flow, .shape = *shape, .fails = fails});
    return a_.void_value();
}

auto unwrap::analyze_failure_is_set(inst_id inst) -> result<operand> {
    const auto of{as_inst(a_.mod().data_of(inst).un.operand)};
    const auto found{of ? a_.failures_.find(*of) : a_.failures_.end()};
    // A return whose value failed recorded nothing, and was reported
    if (found == a_.failures_.end()) { return stdx::err{stop::POISON}; }
    const auto& failure{found->second};
    if (!failure || failure->flow.known) {
        const bool failed{failure && failure->flow.known->is_break};
        return a_.comp_.constants().intern(failed, a_.builtin(types::type_kind::BOOL));
    }

    if (failure->fails) {
        return a_.comp_.constants().intern(*failure->fails, a_.builtin(types::type_kind::BOOL));
    }
    return operand{failure->flow.is_break};
}

auto unwrap::analyze_failure_residual(inst_id inst) -> result<operand> {
    const auto of{as_inst(a_.mod().data_of(inst).un.operand)};
    const auto found{of ? a_.failures_.find(*of) : a_.failures_.end()};
    if (found == a_.failures_.end()) { return stdx::err{stop::POISON}; }
    ASSERT(found->second, "AstGen reads a residual only after a failure");

    const auto& failure{*found->second};
    if (!failure.flow.known && failure.shape.residual->get_kind() == types::type_kind::VOID_) {
        return a_.void_value();
    }
    return residual_capture(failure.flow, failure.shape);
}

auto unwrap::analyze_ret_residual(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    ASSERT(!a_.propagations_.empty(), "AstGen only returns a residual inside a `?`");
    // A residual that couldn't be rebuilt was reported, as an impl missing `from_residual`
    if (!a_.propagations_.back().rewrapped) { return stdx::err{stop::POISON}; }

    if (const auto& failure{a_.propagations_.back().test_failure}) {
        if (a_.is_comptime()) {
            return a_.comp_.report(a_.u_, src, sema::error::STATIC_ASSERTION_FAILED, *failure);
        }

        auto& ctx{a_.comp_.ctx()};
        auto& text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
        TRY(a_.fail_test(a_.constant(a_.comp_.constants().intern(*failure, text_type), text_type),
                         src));
        return a_.void_value();
    }

    const auto& rewrapped{*a_.propagations_.back().rewrapped};
    auto&       ret{*a_.fn_->return_type};
    if (a_.is_comptime()) {
        const auto returned{
            TRY(a_.coerce_to(rewrapped, ret, src, {.what = use_site::kind::RETURN}))};
        TRY(a_.reject_escaping_memory(TRY(a_.require_comptime(returned, src)), src));
        a_.jump_.emplace(jump::kind::RETURN, stdx::none, returned);
        return a_.void_value();
    }

    // An `async fn` that fails is as finished as one that returns
    if (a_.generating_) {
        TRY(generators{a_}.finish_async(rewrapped, src));
    } else if (ret.get_kind() == types::type_kind::VOID_) {
        a_.builder_.emit_return();
    } else {
        a_.builder_.emit_return(TRY(a_.as_runtime(rewrapped, src)));
    }

    return a_.void_value();
}

auto unwrap::analyze_residual_item(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    ASSERT(!a_.propagations_.empty() && a_.generating_,
           "AstGen yields a residual only in a generator");
    if (!a_.propagations_.back().rewrapped) { return stdx::err{stop::POISON}; }
    return a_.coerce_to(*a_.propagations_.back().rewrapped, *a_.generating_->yields, src, {});
}

} // namespace ghoti::sema::analysis
