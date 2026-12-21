#pragma once

#include <stdx/option.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class comparisons {
  public:
    explicit comparisons(analyzer& a) noexcept : a_{a} {}

    // `a op b` for a struct, union, slice or array, through `builtin`'s comparison interfaces.
    // None when another path compares them, or reports why it can't
    [[nodiscard]] auto compare_through_interfaces(tag               t,
                                                  operand&          lhs,
                                                  operand&          rhs,
                                                  stdx::option<ref> lhs_ref,
                                                  stdx::option<ref> rhs_ref,
                                                  const source&     src)
        -> result<stdx::option<operand>>;

  private:
    using use_site = analyzer::use_site;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
