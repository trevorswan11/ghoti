#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/segment.hh"
#include "support/diagnostic.hh"
#include "types/alignment.hh"
#include "types/type.hh"

namespace ghoti::gir {

class builder {
  public:
    constexpr builder() noexcept = default;
    constexpr explicit builder(function& fn, segment& seg) noexcept
        : function_{fn}, segment_{seg} {}
    ~builder() = default;
    MAKE_PINNED(builder);

    MAKE_GETTER(function, stdx::option<function&>);
    MAKE_GETTER(segment, stdx::option<segment&>);
    MAKE_GETTER(location, stdx::option<source_location>);
    MAKE_GETTER(scope, stdx::option<u32>);

    constexpr auto set_insert_point(function& fn, segment& seg) noexcept -> void {
        function_.emplace(fn);
        segment_.emplace(seg);
    }

    // Leaves the builder with nowhere to emit, as it is before any function is being built
    constexpr auto clear_insert_point() noexcept -> void {
        function_.reset();
        segment_.reset();
    }

    constexpr auto set_segment(segment& seg) noexcept -> void { segment_.emplace(seg); }
    constexpr auto set_location(stdx::option<source_location> loc) noexcept -> void {
        location_ = loc;
    }
    // The lexical block every instruction emitted from here on is in
    constexpr auto set_scope(stdx::option<u32> scope) noexcept -> void { scope_ = scope; }
    // While set, instructions go in just before the active segment's terminator
    constexpr auto               set_splice(bool splice) noexcept -> void { splice_ = splice; }
    [[nodiscard]] constexpr auto is_splicing() const noexcept -> bool { return splice_; }

    auto emit_instruction(instruction_draft draft) -> instruction&;
    // Tags the most recent `CALL` in the active segment with `@call`'s modifier and returns it
    auto mark_last_call(ast::call_modifier modifier) -> stdx::option<instruction&>;
    auto emit_alloca(types::type&                   type,
                     std::string_view               name      = {},
                     bool                           is_const  = false,
                     stdx::option<types::alignment> alignment = stdx::none) -> local_id;

    // An alloca hoisted into the function's entry segment (before its terminator) so it dominates
    // every use, no matter which segment is currently being built.
    auto emit_alloca_in_entry(types::type& type, bool is_const = false) -> local_id;

    // A store spliced into the entry segment, paired with `emit_alloca_in_entry` to initialize a
    // hoisted slot from an entry-live value (a parameter or a compile-time constant).
    auto emit_store_in_entry(local_id dest, value val, bool is_volatile = false) -> void;
    auto emit_load(local_id src, types::type& type) -> local_id;
    auto emit_load(value src, types::type& type, stdx::option<types::alignment> align = stdx::none)
        -> local_id;
    auto emit_store(local_id dest, value val, bool is_volatile = false) -> instruction&;
    auto emit_store(value dest, value val) -> instruction&;
    // Produces a temporary holding the address of a module-level / static-member global.
    auto emit_global_addr(std::string name, types::type& type, bool is_const = false) -> local_id;
    auto emit_make_callable(value ctx, stdx::option<std::string> code_fn, types::type& erased_fn)
        -> local_id;
    auto emit_get_element_ptr(value base, std::vector<value> indices, types::type& result_type)
        -> local_id;
    // The active variant's index of the tagged union at `address`, as a `tag_type`
    auto emit_union_tag(value address, types::type& tag_type) -> local_id;
    // Makes `variant` the active one of the tagged union at `address`
    auto emit_set_union_tag(value address, u32 variant) -> instruction&;
    // Where `variant`'s payload lies in the tagged union at `address`
    auto emit_union_payload_ptr(value address, u32 variant, types::type& payload_type) -> local_id;
    auto emit_address_of(value target, types::type& result_type) -> local_id;
    auto emit_deref(value ptr, types::type& result_type) -> local_id;
    auto emit_binary(instruction_kind kind,
                     value            lhs,
                     value            rhs,
                     types::type&     type,
                     bool             checked    = false,
                     bool             saturating = false) -> local_id;
    auto emit_unary(instruction_kind kind, value operand, types::type& type, bool checked = false)
        -> local_id;
    // `checked` guards a float -> integer cast against a NaN or out-of-range operand
    auto
    emit_cast(instruction_kind kind, value operand, types::type& target_type, bool checked = false)
        -> local_id;
    auto emit_call(std::string_view callee, std::vector<value> args, types::type& return_type)
        -> stdx::option<local_id>;
    // A `SPLAT` ... `REDUCE` vector instruction; `lane_op` is `REDUCE`'s operation
    auto emit_vector_op(instruction_kind   kind,
                        std::vector<value> operands,
                        types::type&       result_type,
                        stdx::option<u8>   lane_op = stdx::none,
                        bool               checked = false) -> local_id;

    // `atomic_op`/`atomic_order`/`atomic_fail_order` carry an atomic builtin's compile-time
    // `AtomicRmwOp`/`MemoryOrder` enum ordinals; unused by every other builtin.
    auto emit_builtin_call(std::string_view   callee,
                           std::vector<value> args,
                           types::type&       return_type,
                           stdx::option<u8>   atomic_op         = stdx::none,
                           stdx::option<u8>   atomic_order      = stdx::none,
                           stdx::option<u8>   atomic_fail_order = stdx::none,
                           bool               checked           = false) -> stdx::option<local_id>;
    auto emit_indirect_call(value callee, std::vector<value> args, types::type& return_type)
        -> stdx::option<local_id>;
    auto emit_inline_asm(inline_asm info, std::vector<value> inputs, types::type& result_type)
        -> stdx::option<local_id>;
    auto emit_return(stdx::option<value> val = stdx::none) -> instruction&;
    auto emit_goto(segment_id target_segment) -> instruction&;
    auto emit_cond_goto(value cond, segment_id true_segment, segment_id false_segment)
        -> instruction&;
    auto emit_unreachable() -> instruction&;
    // Suspends a body `split` rewrites, which returns `val` until it resumes or is cancelled
    auto emit_suspend(stdx::option<value> val, segment_id resume, segment_id cancel)
        -> instruction&;

  private:
    stdx::option<function&>       function_;
    stdx::option<segment&>        segment_;
    stdx::option<source_location> location_;
    stdx::option<u32>             scope_;
    bool                          splice_{false};
};

} // namespace ghoti::gir
