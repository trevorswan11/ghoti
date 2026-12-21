#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class concat {
  public:
    explicit concat(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_concat(inst_id inst) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
