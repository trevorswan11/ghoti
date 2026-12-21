#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class inline_asm {
  public:
    explicit inline_asm(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_asm(inst_id inst) -> result<operand>;

  private:
    // Reports an `asm` whose options, constraints, operands or template don't fit together
    [[nodiscard]] auto check_asm_form(const source& src) -> result<void>;
    // Reports an asm operand `text` of a type with no size to hold in a register
    [[nodiscard]] auto require_register_type(sema::type&      type,
                                             std::string_view role,
                                             std::string_view text,
                                             const source&    src) -> result<void>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
