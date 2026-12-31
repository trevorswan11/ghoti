#pragma once

#include <string>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

class generics {
  public:
    explicit generics(compilation& c) noexcept : c_{c} {}

    // `g(args...)` as a pattern, for a type constructor called with an `auto` among `args`
    [[nodiscard]] auto make_ctor_pattern(const generic_fn&          g,
                                         gsl::span<const ip::index> args,
                                         stdx::option<ip::index>    ctor) -> types::type&;
    // The type a pattern like `&auto` takes for an argument of `element`, none for a `Ctor(auto)`
    [[nodiscard]] auto pattern_over(types::type& pattern, types::type& element)
        -> stdx::option<types::type&>;
    // Why `given` isn't an instance of the ctor `pattern` names with arguments that fit it
    [[nodiscard]] auto ctor_pattern_mismatch(const types::ctor_pattern& pattern, types::type& given)
        -> stdx::option<std::string>;
    // Whether `given` is an instance of the ctor `pattern` names with arguments that fit it
    [[nodiscard]] auto fits_ctor_pattern(const types::ctor_pattern& pattern, types::type& given)
        -> bool;
    [[nodiscard]] static auto is_generic(const unit& u, inst_id func) -> bool;
    // Whether a type spells `auto` in any part of it, as a parameter's pattern does
    [[nodiscard]] static auto holds_auto(const types::type& t) -> bool;
    [[nodiscard]] auto
    declare_generic(const unit& u, decl_id decl, inst_id func, const member_context& member)
        -> result<operand>;
    // The instance a binding names, created on first use
    [[nodiscard]] auto instance_for(generic_fn& g, generic_binding binding)
        -> result<gsl::not_null<instance*>>;
    // A type as a monomorph's symbol spells it
    [[nodiscard]] auto mangle_type(const types::type& t) -> std::string;

  private:
    // Whether two compile-time arguments of a type constructor make the same instance
    [[nodiscard]] auto same_argument(ip::index a, ip::index b) -> bool;
    // A template's name for its instances, numbered after the first same-named template
    [[nodiscard]] auto versioned_name(const generic_fn& g) -> std::string;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
