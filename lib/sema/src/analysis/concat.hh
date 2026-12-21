#pragma once

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class concat {
  public:
    explicit concat(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_concat(inst_id inst) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
