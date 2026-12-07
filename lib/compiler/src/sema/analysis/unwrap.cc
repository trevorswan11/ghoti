#include <string>
#include <string_view>
#include <tuple>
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

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/pattern.hh"
#include "compiler/sema/std_names.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace {

[[nodiscard]] auto unref(sema::type& t) -> sema::type& {
    if (t.get_kind() == sema::type_kind::REFERENCE) { return *sema::pointee_of(t); }
    return t;
}

} // namespace

auto analyzer::prelude_impl(sema::type& target, std::string_view name, const source& src)
    -> result<stdx::option<impl_instance&>> {
    const auto iface{TRY(comp_.prelude_type(name, u_, src))};
    for (const auto applied : TRY(comp_.impls_of(target))) {
        if (applied->interface && applied->interface.get() == iface.get()) {
            return stdx::option<impl_instance&>{*applied};
        }
    }

    return stdx::option<impl_instance&>{};
}

auto analyzer::associated_type(impl_instance& applied, std::string_view name, const source& src)
    -> result<stdx::option<sema::type&>> {
    const auto member{TRY(comp_.impl_member(applied, name, src))};
    if (!member) { return stdx::option<sema::type&>{}; }
    const auto index{member->as_opt<ip::index>()};
    if (!index || !comp_.constants().is_type(*index)) { return stdx::option<sema::type&>{}; }
    return stdx::option<sema::type&>{comp_.constants().type_at(*index)};
}

auto analyzer::call_impl_method(impl_instance&       applied,
                                std::string_view     name,
                                std::vector<operand> args,
                                const source&        src) -> result<operand> {
    const auto member{TRY(comp_.impl_member(applied, name, src))};
    if (member) {
        if (const auto fn{member->as_opt<function_ref>()}) {
            return call_with(*fn->fn, std::move(args), src, false);
        }

        if (const auto generic{member->as_opt<generic_ref>()}) {
            std::vector<call_arg> values;
            values.reserve(args.size());
            for (auto& arg : args) { values.emplace_back(call_arg{.value = std::move(arg)}); }
            return call_generic(*generic->fn, std::move(values), src, src);
        }
    }

    // A use can reach an impl missing the method before its conformance check, which reports it
    return stdx::err{stop::POISON};
}

auto analyzer::is_rewrappable(sema::type& type, const source& src) -> result<bool> {
    return TRY(prelude_impl(unref(type), "Rewrappable", src)).has_value();
}

auto analyzer::is_unwrappable(sema::type& type, const source& src) -> result<bool> {
    return TRY(unwrap_shape_of(type, src)).has_value();
}

auto analyzer::unwrap_shape_of(sema::type& operand_type, const source& src)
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

auto analyzer::emit_flow(ref                 operand_ref,
                         const operand&      op,
                         const unwrap_shape& shape,
                         const source&       src) -> result<flow_result> {
    auto& ctx{comp_.ctx()};
    auto& operand_type{type_of(op)};
    auto& target{unref(operand_type)};

    // A value holding types, like `Option(type)`, only branches at compile time
    if (is_comptime() || holds_types(target) || sema::only_at_comptime(target)) {
        return comptime_flow(operand_ref, op, shape, src);
    }

    // `branch` only reads its operand, so a `mut?` reference to it is enough
    gir::value address;
    bool       is_const{true};
    bool       is_poly{false};
    if (operand_type.get_kind() == sema::type_kind::REFERENCE) {
        address  = TRY(as_runtime(op, src));
        is_const = operand_type.is_constant();
        is_poly  = operand_type.is_poly();
    } else {
        const auto storage{TRY(address_of(operand_ref, src))};
        address  = storage.address;
        is_const = !storage.is_mutable;
    }

    auto&                self_ref{ctx.get_reference(sema::types::mut::POLY, target)};
    std::vector<operand> args;
    args.emplace_back(gir::value{address.data, self_ref});
    const auto branched{TRY(call_impl_method(*shape.applied, "branch", std::move(args), src))};
    const auto flow{TRY(as_runtime(branched, src))};
    auto&      flow_type{*flow.type};
    const auto slot{spill(flow, flow_type, false).address};

    auto&      i32_type{ctx.get_int(32, true)};
    const auto tag_at{
        builder_.emit_get_element_ptr(slot, {usize_constant(UNION_TAG_FIELD)}, i32_type)};
    const gir::value tag_value{builder_.emit_load(gir::value{tag_at, i32_type}, i32_type),
                               i32_type};

    const auto break_index{TRY(field_index(flow_type, "break", src))};
    auto&      bool_type{builtin(sema::type_kind::BOOL)};
    const auto is_break{builder_.emit_binary(
        gir::instruction_kind::EQ,
        tag_value,
        constant(comp_.constants().intern(static_cast<i64>(break_index), i32_type), i32_type),
        bool_type)};
    return flow_result{
        .slot     = slot,
        .is_break = gir::value{is_break, bool_type},
        .is_const = is_const,
        .is_poly  = is_poly,
    };
}

auto analyzer::flow_output(const flow_result& flow, const unwrap_shape& shape) -> gir::value {
    auto&      out_ref{comp_.ctx().get_reference(sema::types::mut::POLY, *shape.output)};
    const auto payload_at{
        builder_.emit_get_element_ptr(flow.slot, {usize_constant(UNION_PAYLOAD_FIELD)}, out_ref)};
    const auto out_address{builder_.emit_load(gir::value{payload_at, out_ref}, out_ref)};
    return gir::value{builder_.emit_load(gir::value{out_address, out_ref}, *shape.output),
                      *shape.output};
}

auto analyzer::propagation_for(const operand& op, const unwrap_shape& shape, const source& src)
    -> result<propagation> {
    auto& ctx{comp_.ctx()};
    if (!fn_) {
        return comp_.report(u_,
                            src,
                            sema::error::UNWRAP_OUTSIDE_FUNCTION,
                            "the '?' operator can only be used inside a function");
    }

    if (fn_->infers_return) {
        return comp_.report(u_,
                            src,
                            sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                            "the '?' operator requires the enclosing function's return type to "
                            "be written explicitly rather than inferred with 'auto'");
    }

    auto&      operand_type{type_of(op)};
    auto&      ret{unref(*fn_->return_type)};
    const auto rewrap{TRY(prelude_impl(ret, "Rewrappable", src))};

    // A `test` block has no result to rebuild, so a residual there fails the test, like Zig's `try`
    if (!rewrap && fn_->is_test) {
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
        return comp_.report(
            u_,
            src,
            sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
            fmt::format("the '?' operator propagates a '{}' residual ('{}') but '{}' does not "
                        "implement '{}'",
                        ctx.type_display_name(operand_type),
                        ctx.type_display_name(*shape.residual),
                        ctx.type_display_name(*fn_->return_type),
                        sema::builtin_display_name(*u_.source, "Rewrappable")));
    }

    // `from_residual`'s parameter names what it rebuilds from, else the impl's `From`
    stdx::option<sema::type&> from;
    if (const auto member{TRY(comp_.impl_member(*rewrap, "from_residual", src))}) {
        if (const auto fn{member->as_opt<function_ref>()}; fn && !fn->fn->params.empty()) {
            from.emplace(*fn->fn->params.front());
        }
    }

    if (!from) { from = TRY(associated_type(*rewrap, "From", src)); }
    // An impl without a `From` type is reported by its conformance check
    if (!from) { return stdx::err{stop::POISON}; }

    auto&      residual{*shape.residual};
    const bool to_any_error{residual.get_kind() == sema::type_kind::ENUM && is_any_error(*from)};
    if (!sema::is_same_unqualified(residual, *from) && !sema::is_assignable(residual, *from) &&
        !sema::is_implicit_widenable(residual, *from) && !to_any_error) {
        std::string reason;
        if (const auto why{sema::cast_rejection_reason(
                residual, *from, comp_.ptr_bits(), ctx.user_type_names)}) {
            reason = fmt::format(" ({})", *why);
        } else if (is_any_error(*from)) {
            reason = " (only an enum's value converts to 'AnyError')";
        }

        return comp_.report(
            u_,
            src,
            sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
            fmt::format("the '?' operator propagates a '{}' residual ('{}') but '{}' is not "
                        "rebuildable from '{}'{}; implement '{} for {}' with From = '{}'",
                        ctx.type_display_name(operand_type),
                        ctx.type_display_name(residual),
                        ctx.type_display_name(*fn_->return_type),
                        ctx.type_display_name(residual),
                        reason,
                        sema::builtin_display_name(*u_.source, "Rewrappable"),
                        ctx.type_display_name(*fn_->return_type),
                        ctx.type_display_name(residual)));
    }

    return propagation{
        .flow = {}, .shape = shape, .rewrap = *rewrap, .from = &*from, .rewrapped = {}};
}

auto analyzer::analyze_unwrap(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  op{TRY(resolve_value(operand_ref, src))};

    // `.name(args)?` waits for the payload type whose member it calls
    if (const auto call{op.as_opt<implicit_call>()};
        call && mod().tag_of(call->inst) == tag::call) {
        return implicit_unwrap{.inst = inst, .call = call->inst};
    }
    return unwrap_value(inst, op);
}

auto analyzer::unwrap_value(inst_id inst, const operand& op) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  kind{static_cast<unwrap_kind>(rec.u32_field())};
    const auto  failure{rec.body_field()};
    const bool  propagates{kind == unwrap_kind::PROPAGATE};
    auto&       operand_type{type_of(op)};
    if (operand_type.is_poison()) { return stdx::err{stop::POISON}; }

    auto&      ctx{comp_.ctx()};
    const auto shape{TRY(unwrap_shape_of(operand_type, src))};
    if (!shape) {
        // A two-field tagged union is likely meant to unwrap
        std::string note;
        if (const auto un{unref(operand_type).get_data().as_opt<sema::types::union_t>()};
            un && !un->is_untagged && un->fields.size() == 2) {
            note = fmt::format("; add 'impl {} for {}'",
                               sema::builtin_display_name(*u_.source, "Unwrappable"),
                               ctx.type_display_name(operand_type));
        }

        return comp_.report(u_,
                            src,
                            sema::error::UNWRAP_ON_NON_RESULT,
                            fmt::format("the postfix '{}' operator expects a type implementing "
                                        "'{}'; '{}' does not implement it{}",
                                        propagates ? "?" : "!",
                                        sema::builtin_display_name(*u_.source, "Unwrappable"),
                                        ctx.type_display_name(operand_type),
                                        note));
    }

    stdx::option<propagation> propagated;
    if (propagates) { propagated.emplace(TRY(propagation_for(op, *shape, src))); }
    const auto flow{TRY(emit_flow(operand_ref, op, *shape, src))};

    // At compile time the `continue` payload is a reference to the result, and `void` has one value
    if (flow.known && !flow.known->is_break) {
        if (shape->output->get_kind() == sema::type_kind::VOID_) { return void_value(); }
        const auto referent{flow.known->payload ? comptime_referent(operand{*flow.known->payload})
                                                : stdx::none};
        if (!referent) { return comp_.needs_runtime(u_, src); }
        return operand{*referent};
    }

    if (flow.known && propagated) {
        propagated->flow = flow;
        propagations_.emplace_back(std::move(*propagated));
        const auto out{analyze_body(failure)};
        propagations_.pop_back();
        DISCARD(TRY(out));
        return void_value();
    }

    if (flow.known) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            shape->residual->get_kind() == sema::type_kind::VOID_
                                ? "'!' unwrapped an empty optional"
                                : "'!' unwrapped an errored result");
    }

    const auto payload_seg{new_segment()};
    const auto diverge_seg{new_segment()};
    builder_.emit_cond_goto(flow.is_break, diverge_seg, payload_seg);

    switch_to(diverge_seg);
    if (propagated) {
        propagated->flow = flow;
        propagations_.emplace_back(std::move(*propagated));
        const auto out{analyze_body(failure)};
        propagations_.pop_back();
        DISCARD(TRY(out));
    } else {
        TRY(emit_panic(shape->residual->get_kind() == sema::type_kind::VOID_
                           ? "'!' unwrapped an empty optional"
                           : "'!' unwrapped an errored result",
                       src));
    }

    switch_to(payload_seg);
    return flow_output(flow, *shape);
}

auto analyzer::comptime_flow(ref                 operand_ref,
                             const operand&      op,
                             const unwrap_shape& shape,
                             const source&       src) -> result<flow_result> {
    auto& ctx{comp_.ctx()};
    auto& pool{comp_.constants()};
    auto& operand_type{type_of(op)};
    auto& target{unref(operand_type)};

    // A `let mut` is the memory `branch` sees, so a capture by reference writes into it
    stdx::option<comptime_place> place;
    bool                         is_const{true};
    if (operand_type.get_kind() == sema::type_kind::REFERENCE) {
        place    = memory_place(op);
        is_const = operand_type.is_constant();
    } else if (auto inst{as_inst(operand_ref)}) {
        if (mod().tag_of(*inst) == tag::load) { inst = as_inst(mod().data_of(*inst).un.operand); }
        if (const auto found{inst ? values_.find(*inst) : values_.end()}; found != values_.end()) {
            if (const auto held{found->second.as_opt<comptime_place>()}) {
                place    = *held;
                is_const = false;
            }
        }
    }

    if (!place) {
        const auto read{TRY(read_through_reference(op, src))};
        const auto known{TRY(require_comptime(read, src))};
        place = comp_.new_alloc({
            .type                = target,
            .contents            = {.whole = known, .parts = {}},
            .frame               = frame_,
            .runtime_depth       = runtime_depth_,
            .keeps_comptime_type = false,
        });
    }

    auto&                self_ref{ctx.get_reference(sema::types::mut::POLY, target)};
    std::vector<operand> args;
    args.emplace_back(memory_address(*place, self_ref));
    const auto branched{TRY(call_impl_method(*shape.applied, "branch", std::move(args), src))};
    const auto flow{comptime_value(branched)};
    const auto un{flow ? known_as<ip::union_value>(pool, *flow) : stdx::none};
    if (!un) { return comp_.needs_runtime(u_, src); }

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

auto analyzer::bind_unwrapped(gsl::span<const inst_id> body, u32 slot, const operand& value)
    -> void {
    for (const auto i : body) {
        if (mod().tag_of(i) != tag::bind) { continue; }
        record_reader b{record(i)};
        b.skip_str();
        if (b.u32_field() == slot) { values_.insert_or_assign(i, value); }
    }
}

auto analyzer::payload_capture(const ast::capture_t& capture,
                               const flow_result&    flow,
                               const unwrap_shape&   shape) -> result<operand> {
    auto&                             output{*shape.output};
    const sema::pattern::capture_site site{
        .capture = capture, .value_type = output, .place_is_const = flow.is_const};
    auto& cap_type{*TRY(capture_type(
        site, {.is_const = flow.is_const, .is_addressable = true, .is_poly = flow.is_poly}))};
    if (flow.known) { return known_capture(capture, flow, cap_type); }

    // The `continue` payload is a reference to the output inside the operand
    auto&      out_ref{comp_.ctx().get_reference(sema::types::mut::POLY, output)};
    const auto payload_at{
        builder_.emit_get_element_ptr(flow.slot, {usize_constant(UNION_PAYLOAD_FIELD)}, out_ref)};
    const auto       out_address{builder_.emit_load(gir::value{payload_at, out_ref}, out_ref)};
    const gir::value slot{builder_.emit_alloca(cap_type), cap_type};
    if (capture.modifier.is_value()) {
        const auto copied{builder_.emit_load(gir::value{out_address, out_ref}, output)};
        builder_.emit_store(slot, gir::value{copied, output}).is_initializer = true;
    } else {
        builder_.emit_store(slot, gir::value{out_address, cap_type}).is_initializer = true;
    }

    return operand{slot_value{.address = slot, .type = &cap_type}};
}

auto analyzer::known_capture(const ast::capture_t& capture,
                             const flow_result&    flow,
                             sema::type&           cap_type) -> result<operand> {
    const source src{*capture.payload};
    const auto   payload{flow.known->payload ? operand{*flow.known->payload} : void_value()};
    if (capture.modifier.is_value()) {
        const auto referent{comptime_referent(payload)};
        if (!referent) { return comp_.needs_runtime(u_, src); }
        return operand{*referent};
    }

    // A capture by reference is the payload's address, at the capture's type
    if (const auto at{memory_place(payload)}) { return operand{memory_address(*at, cap_type)}; }
    auto&      pool{comp_.constants()};
    const auto known{comptime_value(payload)};
    const auto address{known && !pool.is_type(*known) ? known_as<ip::address_value>(pool, *known)
                                                      : stdx::none};
    if (!address) { return comp_.needs_runtime(u_, src); }
    return operand{pool.intern(ip::address_value{*address}, cap_type)};
}

auto analyzer::residual_capture(const flow_result& flow, const unwrap_shape& shape) -> operand {
    if (flow.known) { return flow.known->payload ? operand{*flow.known->payload} : void_value(); }

    auto&      residual{*shape.residual};
    const auto residual_at{
        builder_.emit_get_element_ptr(flow.slot, {usize_constant(UNION_PAYLOAD_FIELD)}, residual)};
    const auto       loaded{builder_.emit_load(gir::value{residual_at, residual}, residual)};
    const gir::value slot{builder_.emit_alloca(residual), residual};
    builder_.emit_store(slot, gir::value{loaded, residual}).is_initializer = true;
    return operand{slot_value{.address = slot, .type = &residual}};
}

auto analyzer::capture_shape(const operand&                      op,
                             const stdx::option<ast::capture_t>& residual,
                             std::string_view                    construct,
                             const source&                       cond_src,
                             const source&                       src) -> result<unwrap_shape> {
    auto& operand_type{type_of(op)};
    if (operand_type.is_poison()) { return stdx::err{stop::POISON}; }

    auto&      ctx{comp_.ctx()};
    const auto shape{TRY(unwrap_shape_of(operand_type, src))};
    if (!shape) {
        return comp_.report(u_,
                            cond_src,
                            sema::error::ILLEGAL_UNWRAP_CAPTURE,
                            fmt::format("A capture on `{}` needs a condition that implements "
                                        "'{}'; '{}' does not",
                                        construct,
                                        sema::builtin_display_name(*u_.source, "Unwrappable"),
                                        ctx.type_display_name(operand_type)));
    }

    if (!residual) { return *shape; }
    const source residual_src{*residual->payload};
    if (shape->residual->get_kind() == sema::type_kind::VOID_) {
        return comp_.report(u_,
                            residual_src,
                            sema::error::ILLEGAL_UNWRAP_CAPTURE,
                            fmt::format("'{}' carries nothing when it doesn't unwrap, so its "
                                        "`else` has no value to capture",
                                        ctx.type_display_name(operand_type)));
    }

    if (!residual->modifier.is_value()) {
        return comp_.report(u_,
                            residual_src,
                            sema::error::ILLEGAL_UNWRAP_CAPTURE,
                            "An `else` capture is the residual itself, so it takes no `&` or `^` "
                            "modifier");
    }

    return *shape;
}

auto analyzer::analyze_unwrap_branch(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  cond_ref{*rec.ref_field()};
    const auto  then_body{rec.body_field()};
    const auto  else_body{rec.body_field()};
    const auto& node{u_.source->ast.get_as<ast::if_expr>(*src.as_opt<ast::node_id>())};
    const auto  cond_src{as_inst(cond_ref).transform([&](inst_id i) { return src_of(i); })};

    const auto op{TRY(resolve_value(cond_ref, src))};
    const auto shape{TRY(capture_shape(op, node.else_capture, "if", cond_src.value_or(src), src))};
    const auto flow{TRY(emit_flow(cond_ref, op, shape, src))};

    // At compile time only the arm `branch` picks is analyzed
    if (flow.known) {
        const bool taken{!flow.known->is_break};
        const auto body{taken ? then_body : else_body};
        if (taken) {
            bind_unwrapped(body, 0, TRY(payload_capture(*node.payload_capture, flow, shape)));
        } else if (node.else_capture) {
            bind_unwrapped(body, 1, residual_capture(flow, shape));
        }

        const auto out{TRY(analyze_body(body))};
        if (jump_) { return void_value(); }
        return out.yielded.value_or(void_value());
    }

    const auto then_seg{new_segment()};
    const auto else_seg{new_segment()};
    const auto merge{new_segment()};
    builder_.emit_cond_goto(flow.is_break, else_seg, then_seg);

    std::vector<incoming> arrivals;
    const auto            branch{runtime_branch()};
    for (const auto& [seg, body, is_payload] :
         {std::tuple{then_seg, then_body, true}, std::tuple{else_seg, else_body, false}}) {
        switch_to(seg);
        if (is_payload) {
            const auto captured{TRY(payload_capture(*node.payload_capture, flow, shape))};
            bind_unwrapped(body, 0, captured);
        } else if (node.else_capture) {
            bind_unwrapped(body, 1, residual_capture(flow, shape));
        }

        const auto out{TRY(analyze_body(body))};
        if (out.yielded && !terminated()) {
            arrivals.emplace_back<incoming>(
                {.seg = builder_.get_segment()->get_id(), .value = *out.yielded, .src = src});
            emit_goto(merge);
        }
    }

    return finish_merge(arrivals, merge, src);
}

auto analyzer::analyze_residual(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    ASSERT(!propagations_.empty(), "AstGen only places a residual inside a `?`");
    auto& p{propagations_.back()};
    auto& residual_type{*p.shape.residual};

    operand residual{void_value()};
    if (p.flow.known) {
        residual = residual_capture(p.flow, p.shape);
    } else if (residual_type.get_kind() != sema::type_kind::VOID_) {
        const auto payload_at{builder_.emit_get_element_ptr(
            p.flow.slot, {usize_constant(UNION_PAYLOAD_FIELD)}, residual_type)};
        residual =
            gir::value{builder_.emit_load(gir::value{payload_at, residual_type}, residual_type),
                       residual_type};
    }

    auto&      from{*p.from};
    const auto converted{TRY(coerce_to(residual, from, src, {.what = use_site::kind::RETURN}))};

    // An errdefer reads the residual from its own slot
    operand kept{void_value()};
    if (p.flow.known) {
        kept = converted;
    } else if (from.get_kind() != sema::type_kind::VOID_) {
        const auto slot{spill(TRY(as_runtime(converted, src)), from, false)};
        kept = slot_value{.address = slot.address, .type = &from};
    }

    // A failed test has nothing to rebuild
    if (p.test_failure) {
        p.rewrapped.emplace(void_value());
        return kept;
    }

    std::vector<operand> args;
    args.emplace_back(converted);
    p.rewrapped.emplace(TRY(call_impl_method(*p.rewrap, "from_residual", std::move(args), src)));
    return kept;
}

auto analyzer::analyze_ret_failure(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    if (!fn_) { return return_outside_function(src); }
    const auto operand_ref{mod().data_of(inst).un.operand};
    const auto value{TRY(resolve_value(operand_ref, src))};

    // A written return type was checked with its declaration, but an inferred one is known here
    auto&      returned{fn_->return_type->get_kind() == sema::type_kind::AUTO ? type_of(value)
                                                                              : *fn_->return_type};
    const auto shape{TRY(unwrap_shape_of(returned, src))};
    if (!shape) {
        return comp_.report(u_,
                            src,
                            sema::error::ERRDEFER_IN_INFALLIBLE_FN,
                            fmt::format("errdefer can only be used in a function returning a "
                                        "fallible type, but '{}' does not implement "
                                        "'{}'",
                                        comp_.ctx().type_display_name(returned),
                                        sema::builtin_display_name(*u_.source, "Unwrappable")));
    }

    const auto flow{TRY(emit_flow(operand_ref, value, *shape, src))};
    failures_.insert_or_assign(inst, returned_failure{.flow = flow, .shape = *shape});
    return void_value();
}

auto analyzer::analyze_failure_is_set(inst_id inst) -> result<operand> {
    const auto of{as_inst(mod().data_of(inst).un.operand)};
    const auto found{of ? failures_.find(*of) : failures_.end()};
    // A return whose value failed recorded nothing, and was reported
    if (found == failures_.end()) { return stdx::err{stop::POISON}; }
    const auto& failure{found->second};
    if (!failure || failure->flow.known) {
        const bool failed{failure && failure->flow.known->is_break};
        return comp_.constants().intern(failed, builtin(sema::type_kind::BOOL));
    }

    return operand{failure->flow.is_break};
}

auto analyzer::analyze_failure_residual(inst_id inst) -> result<operand> {
    const auto of{as_inst(mod().data_of(inst).un.operand)};
    const auto found{of ? failures_.find(*of) : failures_.end()};
    if (found == failures_.end()) { return stdx::err{stop::POISON}; }
    ASSERT(found->second, "AstGen reads a residual only after a failure");

    const auto& failure{*found->second};
    if (!failure.flow.known && failure.shape.residual->get_kind() == sema::type_kind::VOID_) {
        return void_value();
    }
    return residual_capture(failure.flow, failure.shape);
}

auto analyzer::analyze_ret_residual(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    ASSERT(!propagations_.empty(), "AstGen only returns a residual inside a `?`");
    // A residual that couldn't be rebuilt was reported, as an impl missing `from_residual`
    if (!propagations_.back().rewrapped) { return stdx::err{stop::POISON}; }

    if (const auto& failure{propagations_.back().test_failure}) {
        if (is_comptime()) {
            return comp_.report(u_, src, sema::error::STATIC_ASSERTION_FAILED, *failure);
        }

        auto& ctx{comp_.ctx()};
        auto& text_type{ctx.get_slice(sema::types::mut::CONSTANT, false, ctx.get_int(8, false))};
        TRY(fail_test(constant(comp_.constants().intern(*failure, text_type), text_type), src));
        return void_value();
    }

    const auto& rewrapped{*propagations_.back().rewrapped};
    auto&       ret{*fn_->return_type};
    if (is_comptime()) {
        const auto returned{TRY(coerce_to(rewrapped, ret, src, {.what = use_site::kind::RETURN}))};
        DISCARD(TRY(require_comptime(returned, src)));
        jump_.emplace(jump::kind::RETURN, stdx::none, returned);
        return void_value();
    }

    if (ret.get_kind() == sema::type_kind::VOID_) {
        builder_.emit_return();
    } else {
        builder_.emit_return(TRY(as_runtime(rewrapped, src)));
    }

    return void_value();
}

} // namespace ghoti::sema::analysis
