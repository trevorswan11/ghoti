#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>

#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/ip/index.hh"

namespace ghoti::sema::analysis {

class entry {
  public:
    explicit entry(analyzer& a) noexcept : a_{a} {}

    // A `test` block's body, which passes when it reaches its end
    [[nodiscard]] auto analyze_test(gsl::span<const inst_id> body) -> result<void>;
    [[nodiscard]] auto builtin_export(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_src(const source& src) -> result<operand>;
    // What a call at `src` passes a tracked callee: this body's own caller when it is tracked too
    [[nodiscard]] auto call_location(const source& src) -> result<operand>;
    // A tracked body's runtime caller location, which its test builtins pass their handlers
    [[nodiscard]] auto tracked_location() const -> stdx::option<gir::value>;
    [[nodiscard]] auto builtin_entry_test_runner(const source& src) -> result<operand>;
    [[nodiscard]] auto builtin_test_functions(const source& src) -> result<operand>;
    // A statement's value, which must be void or a `@[discardable]` call's
    [[nodiscard]] auto analyze_unused(inst_id inst) -> result<operand>;
    // A failed `@expect` reports and goes on, a failed `@require` stops
    [[nodiscard]] auto comptime_expect(gsl::span<const ref> args, const source& src, bool require)
        -> result<operand>;
    [[nodiscard]] auto builtin_skip(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // Calls the skip handler, then leaves the test, or the `@[testing]` helper for good
    [[nodiscard]] auto emit_skip(const gir::value& message, const source& src) -> result<operand>;
    // The text a known string constant holds
    [[nodiscard]] auto known_text(ip::index value) -> stdx::option<std::string>;
    [[nodiscard]] auto builtin_entry_main(const source& src) -> result<operand>;

  private:
    // A `builtin.SourceLocation` of `at` in this body's file, in the enclosing function
    [[nodiscard]] auto location_value(source_location at, const source& src) -> result<operand>;
    // The leftmost operand of the call at `src`, where its location is reported
    [[nodiscard]] auto call_start(const source& src) const -> source;
    // Reports an entry builtin used outside the program's entry code
    [[nodiscard]] auto require_start(std::string_view name, const source& src) -> result<void>;
    // The function an `@export` argument names, none for anything else
    [[nodiscard]] auto export_target(ref arg, const source& src) -> result<stdx::option<instance&>>;
    // An entry point whose body made a parameter compile-time, reported with why
    [[nodiscard]] auto entry_runtime_params(operand entry, std::string_view name)
        -> result<operand>;

  private:
    analyzer& a_;
};

namespace comp {

class entry {
  public:
    explicit entry(compilation& c) noexcept : c_{c} {}

    // Records an `@export`, reporting a symbol already exported by another function
    [[nodiscard]] auto add_export(const unit& u, function_export exported, const source& src)
        -> result<void>;
    // Gives each exported function its symbol and aliases
    auto               apply_exports() -> void;
    [[nodiscard]] auto start_unit() const -> stdx::option<const unit&>;
    // A module-level declaration of `u` named `name`, analyzed
    [[nodiscard]] auto named_decl(const unit& u, std::string_view name, const source& use)
        -> stdx::option<result<operand>>;
    // Whether a call to `fn` may drop its result
    [[nodiscard]] auto is_discardable(instance& fn) -> bool;
    // Whether a call to `fn` releases the value it is called on
    [[nodiscard]] auto is_releasing(const instance& fn) -> bool;
    // The arguments a call of `fn` releases, by its marks or its interface's
    [[nodiscard]] auto released_slots(const instance& fn) -> std::vector<usize>;
    // Whether `fn` is `@[testing]` or written in a test or such a function, so it may end a test
    [[nodiscard]] static auto is_testing(const instance& fn) -> bool;
    // Whether `fn` is `@[track_caller]`, so a call passes it the caller's location last
    [[nodiscard]] static auto tracks_caller(const instance& fn) -> bool;
    // Reports `fn` used as a value at `src` of `u` when it is tracked, which only a call can pass
    [[nodiscard]] auto reject_tracked_value(const instance& fn, const unit& u, const source& src)
        -> result<void>;
    // Per unit, whether the test build runs its tests
    [[nodiscard]] auto test_units() const -> std::vector<bool>;
    // Analyzes a `test` block into a test function
    auto analyze_test(const unit& u, decl_id decl) -> void;

  private:
    // Whether `fn` or the interface member it implements has the attribute `lists` looks for
    template <typename Lists>
    [[nodiscard]] auto says(const instance& fn,
                            bool sema::resolved_attributes::* resolved,
                            const Lists&                      lists) -> bool;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
