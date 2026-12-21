#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class atomics {
  public:
    explicit atomics(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto builtin_atomic(syntax::builtin_t    which,
                                      gsl::span<const ref> args,
                                      const source&        src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    // The argument at `index`, a variant of the `builtin` module's enum `prelude`
    [[nodiscard]] auto atomic_enum_arg(syntax::builtin_t    which,
                                       gsl::span<const ref> args,
                                       usize                index,
                                       std::string_view     prelude,
                                       std::string_view     what,
                                       const source&        src) -> result<atomic_choice>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
