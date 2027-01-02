#pragma once

#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class callables {
  public:
    using captured = analyzer::captured;

  public:
    explicit callables(analyzer& a) noexcept : a_{a} {}

    // A type body's denoted type
    // A local generic's type as written, whatever a call binds left `auto`
    [[nodiscard]] auto local_generic_signature(inst_id func, gsl::span<const ref> captured)
        -> result<gsl::not_null<types::type*>>;
    // The `let` or `const` whose initializer is `value`
    [[nodiscard]] auto binder_of(inst_id value) const -> stdx::option<inst_id>;
    // Whether a closure right after the function literal `func` wraps it
    [[nodiscard]] auto wrapping_closure(inst_id func) const -> bool;
    // A function literal of a runtime body, with the compile-time values its captures read
    [[nodiscard]] auto
    local_function(inst_id                                             func,
                   std::vector<ip::index>                              captures,
                   stdx::option<u32>                                   self_slot   = stdx::none,
                   std::vector<std::pair<u32, std::vector<ip::index>>> known_packs = {},
                   std::vector<u32> pack_captures = {}) -> result<operand>;
    // What a capture known at compile time holds, a function that captures nothing included
    [[nodiscard]] auto known_capture(const operand& value) -> result<stdx::option<ip::index>>;
    // A closure of a runtime body, its environment built here
    [[nodiscard]] auto local_closure(inst_id inst) -> result<operand>;
    // Reads a closure body's captures from its environment parameter
    auto bind_environment(const closure_env& env, const gir::value& self) -> void;
    // Whether a binding declared `declared` may name the function `fn` itself
    [[nodiscard]] auto names_function(const function_ref& fn, types::type& declared) -> bool;
    // A call of a closure's `.thunk`, its environment the first argument
    [[nodiscard]] auto call_thunk(instance& body, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The address of the closure `op` is, spilled when it has none
    [[nodiscard]] auto closure_address(const operand& op, const source& src) -> result<gir::value>;
    // The compile-time value of a callable, none for a closure whose captures aren't known
    [[nodiscard]] auto known_callable(const operand& op) -> stdx::option<ip::index>;
    [[nodiscard]] auto call_closure(const operand&       callee,
                                    instance&            body,
                                    gsl::span<const ref> args,
                                    const source&        src) -> result<operand>;
    // The same with arguments already worked out, as those of a pack spread into the call are
    [[nodiscard]] auto call_closure(const operand&            callee,
                                    instance&                 body,
                                    gsl::span<const call_arg> args,
                                    const source&             src) -> result<operand>;
    // Reports a closure given to a thin `target`, which has nowhere to keep what it captured
    [[nodiscard]] auto
    reject_thin_closure(types::type& given, types::type& target, const source& src) -> result<void>;
    // A function as the `fn(...)` or `^fn(...)` `target`, none when it isn't one of that signature
    [[nodiscard]] auto as_thin_callable(const operand& op, types::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A function or callable value as the erased `target`, none when it isn't one
    [[nodiscard]] auto as_erased_callable(const operand& op, types::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // Whether a capture's source is the binding the literal initializes, not analyzed yet
    [[nodiscard]] auto names_itself(stdx::option<inst_id> from) const -> bool;
    // What `captures` holds for a slot the body reads elsewhere, for the signature to ask its type
    [[nodiscard]] auto capture_placeholder(types::type& type) -> ip::index;
    // The same for a slot holding a pack of such `elements`
    [[nodiscard]] auto pack_placeholder(gsl::span<const ip::index> elements) -> ip::index;

  private:
    using use_site = analyzer::use_site;

  private:
    // The name the `let` right after a function literal binds it to
    [[nodiscard]] auto binding_name_of(inst_id value) const -> std::string_view;
    // A closure that only runs at compile time
    [[nodiscard]] auto comptime_closure(inst_id inst) -> result<operand>;
    // The type of `value` where only the running program knows what it holds
    [[nodiscard]] auto runtime_type(ref value) -> stdx::option<types::type&>;
    // The function type that a literal with no body spells
    [[nodiscard]] auto function_type(inst_id inst) -> result<operand>;
    // A closure's value: its environment, built here or known at compile time
    [[nodiscard]] auto closure_value(inst_id inst) -> result<operand>;
    // A closure's environment built from what it stores
    [[nodiscard]] auto build_environment(const closure_env& env, gsl::span<const gir::value> stored)
        -> gir::value;
    // Reports a closure body called with a runtime environment when it must run at compile time
    [[nodiscard]] auto require_runtime_body(const instance& body, const source& src)
        -> result<void>;
    // A function as a compile-time value of the function type `target`, none when it isn't one
    [[nodiscard]] auto comptime_callable(const operand& op, types::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A generic's instance for the parameters of `signature`
    [[nodiscard]] auto
    instance_for_signature(generic_fn& g, const types::function& signature, const source& src)
        -> result<gsl::not_null<instance*>>;

  private:
    // Calls `body` on the environment `callee` holds, `give` working each of `count` arguments out
    template <typename Give>
    [[nodiscard]] auto call_environment(
        const operand& callee, instance& body, usize count, const source& src, const Give& give)
        -> result<operand>;

    analyzer& a_;
};

} // namespace ghoti::sema::analysis
