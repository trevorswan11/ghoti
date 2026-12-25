#pragma once

#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "gir/instruction.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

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
    [[nodiscard]] auto declare_extern_global(decl_id decl, types::type& type, const source& src)
        -> result<operand>;
    [[nodiscard]] auto analyze_global(decl_id                          decl,
                                      const operand&                   value,
                                      stdx::option<types::type&>       declared,
                                      const sema::resolved_attributes& attrs,
                                      const source&                    src) -> result<operand>;
    // The type a global's initializer is given: the function's own when a callable holds one
    [[nodiscard]] auto callable_init_type(const ip::value& init, types::type& type) -> types::type&;

  private:
    analyzer& a_;
};

namespace comp {

class decls {
  public:
    explicit decls(compilation& c) noexcept : c_{c} {}

    // The declaration's value, analyzing it on first use.
    // A use during its own analysis is a cycle reported at `use`
    [[nodiscard]] auto analyze_decl(const unit& u, decl_id decl, const source& use)
        -> result<operand>;
    // The function type a bodyless literal written as a value spells
    [[nodiscard]] auto function_type_of(const unit& u, inst_id func, const member_context& member)
        -> result<operand>;
    // A member declaration of `n`, analyzed per instance when a comptime call created `n`
    [[nodiscard]] auto analyze_member(nominal& n, decl_id decl, const source& use)
        -> result<operand>;
    // Whether that member is being analyzed, so what reads it now would be a cycle
    [[nodiscard]] auto member_in_progress(nominal& n, decl_id decl) -> bool;
    // An impl member declaration, analyzed once per target
    [[nodiscard]] auto analyze_impl_decl(impl_instance& applied, decl_id decl, const source& use)
        -> result<operand>;
    // The GIR symbol of a module-level declaration, a function's or a global's
    [[nodiscard]] auto symbol_for(const unit& u, decl_id decl, const source& src, bool function)
        -> result<std::string>;
    // `name` declared in `owner`'s scope of `scope`, qualified when another scope shares it
    [[nodiscard]] auto        scoped_symbol(const unit&           scope,
                                            stdx::option<inst_id> owner,
                                            std::string_view      name) -> result<std::string>;
    [[nodiscard]] static auto linkage_of(const decl& d) noexcept -> gir::linkage;
    [[nodiscard]] static auto
    member_linkage(const unit& u, const decl& d, const member_context& member) -> gir::linkage;
    // An `extern` function's declaration, called by its link name
    [[nodiscard]] auto declare_extern(const unit& u, decl_id decl, types::type& type)
        -> result<operand>;
    // The type a declaration's value body declares outright, if any
    [[nodiscard]] static auto declared_nominal(const unit& u, const decl& d)
        -> stdx::option<inst_id>;
    // Analyzes the member declarations of a type a module-level declaration declared
    auto analyze_members(const unit& u, types::type& owner) -> void;
    // The type a declaration's value body declares directly
    [[nodiscard]] auto declared_type(const unit&                   u,
                                     const stdx::option<body_ref>& body,
                                     const operand& value) -> stdx::option<types::type&>;
    // Whether the target has the calling convention a function names
    [[nodiscard]] auto supports_callconv(ast::calling_convention conv) const -> bool;

  private:
    using pending_fields = compilation::pending_fields;

  private:
    // A declaration's value; `state_of` gets its analysis state after `setup` binds its namespace
    template <typename State, typename Setup>
    [[nodiscard]] auto
    resolve_decl(const unit& u, decl_id decl, const source& use, State&& state_of, Setup&& setup)
        -> result<operand>;
    // Whether more than one declaration with storage carries `name`
    [[nodiscard]] auto collides(const std::string& name, bool function) -> result<bool>;
    // The number a qualified symbol names its declaring scope by: a module, type or impl
    [[nodiscard]] auto scope_number(const unit& u, stdx::option<inst_id> owner) -> u32;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
