#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class comparisons {
  public:
    explicit comparisons(analyzer& a) noexcept : a_{a} {}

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
