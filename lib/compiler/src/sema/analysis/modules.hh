#pragma once

#include <string_view>

#include <stdx/option.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"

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

namespace comp {

class modules {
  public:
    explicit modules(compilation& c) noexcept : c_{c} {}

    // The module an import of `u` loads, reached through the name `name`
    [[nodiscard]] auto import_target(const unit& u, import_id import, std::string_view name)
        -> result<operand>;
    // The module-level declaration `name` of `m`
    [[nodiscard]] auto
    module_member(const module_ref& m, std::string_view name, const unit& user, const source& src)
        -> result<operand>;
    [[nodiscard]] auto prelude_module() -> stdx::option<module_ref>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
