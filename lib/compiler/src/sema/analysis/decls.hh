#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class decls {
  public:
    explicit decls(analyzer& a) noexcept : a_{a} {}

    // A module-level declaration's value, emitting its GIR global when it has one
    [[nodiscard]] auto analyze_decl(decl_id decl) -> result<operand>;
    // The wrapper a declaration's parser made for a call writing `written` of its arguments
    [[nodiscard]] auto default_wrapper(const unit&            owner,
                                       decl_id                decl,
                                       usize                  written,
                                       stdx::option<nominal&> scope,
                                       const source&          src) -> result<stdx::option<operand>>;
    // Whether the declaration's value is a type it declares: `const P = struct { ... }`
    [[nodiscard]] auto declares_type(const decl& d) const -> bool;

  private:
    using use_site = analyzer::use_site;

  private:
    [[nodiscard]] auto decl_value(decl_id decl) -> result<operand>;
    // A module-level `comptime let mut`, a compile-time allocation of its own
    [[nodiscard]] auto comptime_global(const decl& d, const source& src) -> result<operand>;
    // A global the linker provides, declared with its type alone
    [[nodiscard]] auto declare_extern_global(decl_id decl, sema::type& type) -> result<operand>;
    [[nodiscard]] auto analyze_global(decl_id                          decl,
                                      const operand&                   value,
                                      stdx::option<sema::type&>        declared,
                                      const sema::resolved_attributes& attrs,
                                      const source&                    src) -> result<operand>;
    // The type a global's initializer is given: the function's own when a callable holds one
    [[nodiscard]] auto callable_init_type(const ip::value& init, sema::type& type) -> sema::type&;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
