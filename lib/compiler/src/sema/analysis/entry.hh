#pragma once

#include "compiler/sema/analysis/analyzer.hh"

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

} // namespace ghoti::sema::analysis
