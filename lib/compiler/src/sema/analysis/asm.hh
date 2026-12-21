#pragma once

#include <string_view>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/type.hh"

namespace ghoti::sema::analysis {

class inline_asm {
  public:
    explicit inline_asm(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_asm(inst_id inst) -> result<operand>;

  private:
    // Reports an `asm` whose options, constraints, operands or template don't fit together
    [[nodiscard]] auto check_asm_form(const source& src) -> result<void>;
    // Reports an asm operand `text` of a type with no size to hold in a register
    [[nodiscard]] auto require_register_type(types::type&     type,
                                             std::string_view role,
                                             std::string_view text,
                                             const source&    src) -> result<void>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
