#include "compiler/gir/builder.hh"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/types/alignment.hh"
#include "compiler/types/type.hh"

namespace ghoti::gir {

auto builder::emit_instruction(instruction_draft draft) -> instruction& {
    PROFILE_FINE_FUNCTION();
    ASSERT(segment_, "Cannot emit instruction without an active segment");
    if (!draft.location && location_) { draft.location = location_; }
    if (!draft.scope && scope_) { draft.scope = scope_; }
    if (splice_) { return segment_->insert_before_terminator(draft); }
    return segment_->append(draft);
}

auto builder::mark_last_call(ast::call_modifier modifier) -> stdx::option<instruction&> {
    ASSERT(segment_, "Cannot mark a call without an active segment");
    auto& instructions{segment_->get_instructions()};
    for (auto it{instructions.rbegin()}; it != instructions.rend(); ++it) {
        if ((*it)->kind == instruction_kind::CALL) {
            (*it)->call_modifier = modifier;
            return **it;
        }
    }

    return stdx::none;
}

auto builder::emit_alloca(types::type& type,
                          std::string_view,
                          bool                           is_const,
                          stdx::option<types::alignment> alignment) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit alloca without an active function");
    const auto slot{function_->next_local_id(local_kind::ALLOCA)};
    emit_instruction({
        .kind      = instruction_kind::ALLOCA,
        .type      = type,
        .result    = slot,
        .operands  = {},
        .is_const  = is_const,
        .alignment = alignment,
    });
    return slot;
}

auto builder::emit_alloca_in_entry(types::type& type, bool is_const) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit alloca without an active function");
    auto       entry{function_->get_segment(segment_id{0})};
    const auto slot{function_->next_local_id(local_kind::ALLOCA)};
    entry->insert_before_terminator({
        .kind     = instruction_kind::ALLOCA,
        .type     = type,
        .result   = slot,
        .operands = {},
        .location = location_,
        .is_const = is_const,
    });
    return slot;
}

auto builder::emit_store_in_entry(local_id dest, value val, bool is_volatile) -> void {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit store without an active function");
    const auto val_type{val.type};
    function_->get_segment(segment_id{0})
        ->insert_before_terminator({
            .kind              = instruction_kind::STORE,
            .type              = val_type,
            .result            = dest,
            .operands          = {std::move(val)},
            .location          = location_,
            .is_initializer    = true,
            .explicit_volatile = is_volatile || (val_type && val_type->is_volatile()),
        });
}

auto builder::emit_load(local_id src, types::type& type) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit load without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind     = instruction_kind::LOAD,
        .type     = type,
        .result   = dest,
        .operands = {value{src, type}},
    });
    return dest;
}

auto builder::emit_load(value src, types::type& type, stdx::option<types::alignment> align)
    -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit load without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
                         .kind     = instruction_kind::LOAD,
                         .type     = type,
                         .result   = dest,
                         .operands = {std::move(src)},
                     })
        .align = align;
    return dest;
}

auto builder::emit_store(local_id dest, value val, bool is_volatile) -> instruction& {
    PROFILE_FINE_FUNCTION();
    const auto val_type{val.type};
    return emit_instruction({
        .kind              = instruction_kind::STORE,
        .type              = val_type,
        .result            = dest,
        .operands          = {std::move(val)},
        .explicit_volatile = is_volatile || (val_type && val_type->is_volatile()),
    });
}

auto builder::emit_store(value dest, value val) -> instruction& {
    PROFILE_FINE_FUNCTION();
    const auto val_type{val.type};
    const bool is_vol{(dest.type && dest.type->is_volatile()) ||
                      (val.type && val.type->is_volatile())};
    if (const auto dest_local{dest.as_opt<local_id>()}) {
        return emit_instruction({
            .kind              = instruction_kind::STORE,
            .type              = val_type,
            .result            = *dest_local,
            .operands          = {std::move(val)},
            .explicit_volatile = is_vol,
        });
    }
    return emit_instruction({
        .kind              = instruction_kind::STORE,
        .type              = val_type,
        .result            = stdx::none,
        .operands          = {std::move(dest), std::move(val)},
        .explicit_volatile = is_vol,
    });
}

auto builder::emit_get_element_ptr(value base, std::vector<value> indices, types::type& result_type)
    -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit GEP instruction without an active function");
    const auto         dest{function_->next_local_id(local_kind::TEMPORARY)};
    std::vector<value> operands;
    operands.reserve(1 + indices.size());
    operands.emplace_back(std::move(base));
    for (auto&& idx : indices) { operands.emplace_back(std::move(idx)); }
    emit_instruction({
        .kind     = instruction_kind::GET_ELEMENT_PTR,
        .type     = result_type,
        .result   = dest,
        .operands = std::move(operands),
    });
    return dest;
}

auto builder::emit_union_tag(value address, types::type& tag_type) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit union_tag instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind     = instruction_kind::UNION_TAG,
        .type     = tag_type,
        .result   = dest,
        .operands = {std::move(address)},
    });
    return dest;
}

auto builder::emit_set_union_tag(value address, u32 variant) -> instruction& {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit set_union_tag instruction without an active function");
    return emit_instruction({
        .kind     = instruction_kind::SET_UNION_TAG,
        .operands = {std::move(address)},
        .variant  = variant,
    });
}

auto builder::emit_union_payload_ptr(value address, u32 variant, types::type& payload_type)
    -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit union_payload_ptr instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind     = instruction_kind::UNION_PAYLOAD_PTR,
        .type     = payload_type,
        .result   = dest,
        .operands = {std::move(address)},
        .variant  = variant,
    });
    return dest;
}

auto builder::emit_address_of(value target, types::type& result_type) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit address_of instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind     = instruction_kind::ADDRESS_OF,
        .type     = result_type,
        .result   = dest,
        .operands = {std::move(target)},
    });
    return dest;
}

auto builder::emit_deref(value ptr, types::type& result_type) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit deref instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind     = instruction_kind::DEREF,
        .type     = result_type,
        .result   = dest,
        .operands = {std::move(ptr)},
    });
    return dest;
}

auto builder::emit_global_addr(std::string name, types::type& type, bool is_const) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit global_addr instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind        = instruction_kind::GLOBAL_ADDR,
        .type        = type,
        .result      = dest,
        .operands    = {},
        .callee_name = std::move(name),
        .is_const    = is_const,
    });
    return dest;
}

auto builder::emit_make_callable(value                     ctx,
                                 stdx::option<std::string> code_fn,
                                 types::type&              erased_fn) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit make_callable instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind        = instruction_kind::MAKE_CALLABLE,
        .type        = erased_fn,
        .result      = dest,
        .operands    = {std::move(ctx)},
        .callee_name = std::move(code_fn),
    });
    return dest;
}

auto builder::emit_binary(
    instruction_kind kind, value lhs, value rhs, types::type& type, bool checked, bool saturating)
    -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit binary instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind          = kind,
        .type          = type,
        .result        = dest,
        .operands      = {std::move(lhs), std::move(rhs)},
        .is_checked    = checked,
        .is_saturating = saturating,
    });
    return dest;
}

auto builder::emit_unary(instruction_kind kind, value operand, types::type& type, bool checked)
    -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit unary instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind       = kind,
        .type       = type,
        .result     = dest,
        .operands   = {std::move(operand)},
        .is_checked = checked,
    });
    return dest;
}

auto builder::emit_cast(instruction_kind kind,
                        value            operand,
                        types::type&     target_type,
                        bool             checked) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit cast instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind       = kind,
        .type       = target_type,
        .result     = dest,
        .operands   = {std::move(operand)},
        .is_checked = checked,
    });
    return dest;
}

auto builder::emit_vector_op(instruction_kind   kind,
                             std::vector<value> operands,
                             types::type&       result_type,
                             stdx::option<u8>   lane_op,
                             bool               checked) -> local_id {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit a vector instruction without an active function");
    const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
    emit_instruction({
        .kind       = kind,
        .type       = result_type,
        .result     = dest,
        .operands   = std::move(operands),
        .is_checked = checked,
        .lane_op    = lane_op,
    });
    return dest;
}

auto builder::emit_call(std::string_view callee, std::vector<value> args, types::type& return_type)
    -> stdx::option<local_id> {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit call instruction without an active function");
    if (return_type.get_kind() != types::type_kind::VOID_) {
        const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
        emit_instruction({
            .kind        = instruction_kind::CALL,
            .type        = return_type,
            .result      = dest,
            .operands    = std::move(args),
            .callee_name = std::string{callee},
        });
        return dest;
    }

    emit_instruction({
        .kind        = instruction_kind::CALL,
        .type        = return_type,
        .result      = stdx::none,
        .operands    = std::move(args),
        .callee_name = std::string{callee},
    });
    return stdx::none;
}

auto builder::emit_builtin_call(std::string_view   callee,
                                std::vector<value> args,
                                types::type&       return_type,
                                stdx::option<u8>   atomic_op,
                                stdx::option<u8>   atomic_order,
                                stdx::option<u8>   atomic_fail_order,
                                bool               checked) -> stdx::option<local_id> {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit builtin call instruction without an active function");
    if (return_type.get_kind() != types::type_kind::VOID_) {
        const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
        emit_instruction({
            .kind              = instruction_kind::BUILTIN_CALL,
            .type              = return_type,
            .result            = dest,
            .operands          = std::move(args),
            .callee_name       = std::string{callee},
            .is_checked        = checked,
            .atomic_op         = atomic_op,
            .atomic_order      = atomic_order,
            .atomic_fail_order = atomic_fail_order,
        });
        return dest;
    }

    emit_instruction({
        .kind              = instruction_kind::BUILTIN_CALL,
        .type              = return_type,
        .result            = stdx::none,
        .operands          = std::move(args),
        .callee_name       = std::string{callee},
        .atomic_op         = atomic_op,
        .atomic_order      = atomic_order,
        .atomic_fail_order = atomic_fail_order,
    });
    return stdx::none;
}

auto builder::emit_indirect_call(value callee, std::vector<value> args, types::type& return_type)
    -> stdx::option<local_id> {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit indirect call instruction without an active function");
    args.insert(args.begin(), std::move(callee));
    if (return_type.get_kind() != types::type_kind::VOID_) {
        const auto dest{function_->next_local_id(local_kind::TEMPORARY)};
        emit_instruction({
            .kind        = instruction_kind::CALL,
            .type        = return_type,
            .result      = dest,
            .operands    = std::move(args),
            .callee_name = stdx::none,
        });
        return dest;
    }

    emit_instruction({
        .kind        = instruction_kind::CALL,
        .type        = return_type,
        .result      = stdx::none,
        .operands    = std::move(args),
        .callee_name = stdx::none,
    });
    return stdx::none;
}

auto builder::emit_inline_asm(inline_asm info, std::vector<value> inputs, types::type& result_type)
    -> stdx::option<local_id> {
    PROFILE_FINE_FUNCTION();
    ASSERT(function_, "Cannot emit inline asm without an active function");
    stdx::option<local_id> dest;
    if (info.has_result_slot) { dest = function_->next_local_id(local_kind::TEMPORARY); }
    emit_instruction({
        .kind     = instruction_kind::INLINE_ASM,
        .type     = result_type,
        .result   = dest,
        .operands = std::move(inputs),
        .asm_info = std::move(info),
    });
    return dest;
}

auto builder::emit_return(stdx::option<value> val) -> instruction& {
    PROFILE_FINE_FUNCTION();
    if (val) {
        const auto val_type{val->type};
        return emit_instruction({
            .kind     = instruction_kind::RET,
            .type     = val_type,
            .result   = stdx::none,
            .operands = {std::move(*val)},
        });
    }
    return emit_instruction({
        .kind     = instruction_kind::RET,
        .type     = stdx::none,
        .result   = stdx::none,
        .operands = {},
    });
}

auto builder::emit_goto(segment_id target_segment) -> instruction& {
    PROFILE_FINE_FUNCTION();
    return emit_instruction({
        .kind           = instruction_kind::GOTO,
        .target_segment = target_segment,
    });
}

auto builder::emit_cond_goto(value cond, segment_id true_segment, segment_id false_segment)
    -> instruction& {
    PROFILE_FINE_FUNCTION();
    return emit_instruction({
        .kind          = instruction_kind::COND_GOTO,
        .operands      = {std::move(cond)},
        .true_segment  = true_segment,
        .false_segment = false_segment,
    });
}

auto builder::emit_unreachable() -> instruction& {
    PROFILE_FINE_FUNCTION();
    return emit_instruction({
        .kind = instruction_kind::UNREACHABLE,
    });
}

auto builder::emit_suspend(stdx::option<value> val, segment_id resume, segment_id cancel)
    -> instruction& {
    PROFILE_FINE_FUNCTION();
    return emit_instruction({
        .kind          = instruction_kind::SUSPEND,
        .operands      = val ? operand_draft{std::move(*val)} : operand_draft{},
        .true_segment  = resume,
        .false_segment = cancel,
    });
}

} // namespace ghoti::gir
