#pragma once

#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class unwrap {
  public:
    using flow_result  = analyzer::flow_result;
    using unwrap_shape = analyzer::unwrap_shape;

    explicit unwrap(analyzer& a) noexcept : a_{a} {}

    // Whether a type implements `builtin.Rewrappable`, so a failure can be returned as one
    [[nodiscard]] auto is_rewrappable(types::type& type, const source& src) -> result<bool>;
    // Whether a type implements `builtin.Unwrappable`, so a value of it can be tested for a failure
    [[nodiscard]] auto is_unwrappable(types::type& type, const source& src) -> result<bool>;
    // What unwrapping a `type` gives, none for one that can't be
    [[nodiscard]] auto output_of(types::type& type, const source& src)
        -> result<stdx::option<types::type&>>;
    // `builtin.From(source_type)`
    [[nodiscard]] auto conversion_from(types::type& source_type, const source& src)
        -> result<gsl::not_null<types::type*>>;
    [[nodiscard]] auto analyze_unwrap(inst_id inst) -> result<operand>;
    // Unwraps `op`, the value of `inst`'s operand
    [[nodiscard]] auto unwrap_value(inst_id inst, const operand& op) -> result<operand>;
    // `if (x) |v| a else |e| b`
    [[nodiscard]] auto analyze_unwrap_branch(inst_id inst) -> result<operand>;
    // The shape an `if` or `while` capture unwraps, its `else` capture checked
    [[nodiscard]] auto capture_shape(const operand&                      op,
                                     const stdx::option<ast::capture_t>& residual,
                                     std::string_view                    construct,
                                     const source&                       cond_src,
                                     const source& src) -> result<unwrap_shape>;
    // Has the arms run until the guard ends drop what they leave of `tested`
    [[nodiscard]] auto subject_scope(inst_id construct, ref tested) {
        const auto value{as_inst(tested)};
        a_.subject_scopes_.emplace_back<analyzer::subject_scope>(
            {.construct = construct,
             .subjects  = value ? std::vector{analyzer::tested_subject{*value, {}}}
                                : std::vector<analyzer::tested_subject>{}});
        return gsl::finally([this] { a_.subject_scopes_.pop_back(); });
    }
    // Notes whether the arm about to run takes what it unwraps, which is of type `captured`
    [[nodiscard]] auto note_taken(const stdx::option<ast::capture_t>& capture,
                                  types::type&                        captured) -> result<void>;
    // Binds an unwrapping capture's `bind` in `body` to `value`
    auto bind_unwrapped(gsl::span<const inst_id> body, u32 slot, const operand& value) -> void;
    // Reports a `taken` value whose removal from a `type` leaves something nothing would drop
    [[nodiscard]] auto check_taken_whole(types::type&       type,
                                         const types::type& taken,
                                         const source&      src) -> result<void>;
    // A `|v|` payload capture's slot, a copy or the address the `Flow` holds
    [[nodiscard]] auto payload_capture(const ast::capture_t& capture,
                                       const flow_result&    flow,
                                       const unwrap_shape&   shape) -> result<operand>;
    [[nodiscard]] auto residual_capture(const flow_result& flow, const unwrap_shape& shape)
        -> operand;
    [[nodiscard]] auto analyze_residual(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_ret_residual(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_residual_item(inst_id inst) -> result<operand>;
    // A `return` with errdefers pending asks its value's `branch` whether it fails
    [[nodiscard]] auto analyze_ret_failure(inst_id inst) -> result<operand>;
    // Whether the `ret_failure` `inst` is one, none when only running what it returns can tell
    [[nodiscard]] auto known_failure(inst_id inst) -> stdx::option<bool>;
    [[nodiscard]] auto analyze_failure_is_set(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_failure_residual(inst_id inst) -> result<operand>;
    // The impl of the `builtin` interface `name` for `target`, none when it has none
    [[nodiscard]] auto prelude_impl(types::type& target, std::string_view name, const source& src)
        -> result<stdx::option<impl_instance&>>;
    [[nodiscard]] auto associated_type(impl_instance&   applied,
                                       std::string_view name,
                                       const source&    src) -> result<stdx::option<types::type&>>;
    [[nodiscard]] auto call_impl_method(impl_instance&       applied,
                                        std::string_view     name,
                                        std::vector<operand> args,
                                        const source&        src) -> result<operand>;
    [[nodiscard]] auto unwrap_shape_of(types::type& operand_type, const source& src)
        -> result<stdx::option<unwrap_shape>>;
    // Calls `branch` on the operand's address and tests the `Flow` it returns
    [[nodiscard]] auto
    emit_flow(ref operand_ref, const operand& op, const unwrap_shape& shape, const source& src)
        -> result<flow_result>;

  private:
    using captured         = analyzer::captured;
    using jump             = analyzer::jump;
    using known_flow       = analyzer::known_flow;
    using propagation      = analyzer::propagation;
    using returned_failure = analyzer::returned_failure;
    using use_site         = analyzer::use_site;

  private:
    [[nodiscard]] auto
    known_failure(ref returned, types::type& type, const unwrap_shape& shape, const source& src)
        -> result<stdx::option<bool>>;
    // The value of `type` that `value` names, with any payload undefined
    [[nodiscard]] auto returned_variant(ref value, types::type& type) -> stdx::option<ip::index>;
    // A payload capture of a compile-time `Flow`, the payload or its address
    [[nodiscard]] auto known_capture(const ast::capture_t& capture,
                                     const flow_result&    flow,
                                     types::type&          cap_type) -> result<operand>;
    // Reads the `continue` payload through the reference the `Flow` holds
    [[nodiscard]] auto flow_output(const flow_result& flow, const unwrap_shape& shape)
        -> gir::value;
    [[nodiscard]] auto propagation_for(const operand&      op,
                                       const unwrap_shape& shape,
                                       const source&       src) -> result<propagation>;
    // Runs the operand's `branch` at compile time, on compile-time memory holding it
    [[nodiscard]] auto
    comptime_flow(ref operand_ref, const operand& op, const unwrap_shape& shape, const source& src)
        -> result<flow_result>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
