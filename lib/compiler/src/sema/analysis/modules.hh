#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class modules {
  public:
    explicit modules(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_import(inst_id inst) -> result<operand>;
    [[nodiscard]] auto module_member(const module_ref& m, std::string_view name, const source& src)
        -> result<operand>;
    [[nodiscard]] auto module_decl(const module_ref& m, std::string_view name) const
        -> stdx::option<decl_id>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
