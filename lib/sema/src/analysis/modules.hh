#pragma once

#include <string_view>

#include <stdx/option.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"

namespace ghoti::sema::analysis {

class modules {
  public:
    explicit modules(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto analyze_import(inst_id inst) -> result<operand>;
    [[nodiscard]] auto module_member(const module_ref& m, std::string_view name, const source& src)
        -> result<operand>;
    [[nodiscard]] static auto module_decl(const module_ref& m, std::string_view name)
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
    // Says that `what`, which `owner` declares `name` as, is out of reach of `from`
    [[nodiscard]] auto out_of_reach_of(const mod::module_t&       from,
                                       const mod::module_t&       owner,
                                       ast::access_level          level,
                                       stdx::option<ast::node_id> declared,
                                       std::string_view           name,
                                       const std::string&         what) const -> out_of_reach;
    [[nodiscard]] auto prelude_module() -> stdx::option<module_ref>;
    // The module that the captured value `held` stands for, if it stands for one
    [[nodiscard]] auto captured(ip::index held) const -> stdx::option<module_ref>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
