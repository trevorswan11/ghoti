#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class impls {
  public:
    explicit impls(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_interface_decl(inst_id inst) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
