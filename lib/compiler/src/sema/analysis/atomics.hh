#pragma once

#include <string_view>

#include <gsl/span>
#include <stdx/types.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/syntax/builtins.hh"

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
