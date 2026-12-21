#pragma once

#include <string>
#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/types/type.hh"

namespace ghoti::sema::analysis {

namespace comp {

class conformance {
  public:
    explicit conformance(compilation& c) noexcept : c_{c} {}

    // The target's own function named for one of the interface's methods, which meets it
    [[nodiscard]] auto body_method_for(const impl_instance& applied, std::string_view name)
        -> stdx::option<body_method>;
    // Reports what the impls applied to `target` get wrong, the first time any is applied
    auto check_impls(types::type&                                   target,
                     stdx::option<types::type&>                     iface,
                     gsl::span<const gsl::not_null<impl_instance*>> applied) -> void;
    // Reports a method signature of an interface whose types can't hold their values
    auto check_interface(nominal& iface) -> void;
    // The interfaces `interface : A + B` requires, each reported once if it isn't an interface
    [[nodiscard]] auto interface_requirements(nominal& iface)
        -> gsl::span<const interface_requirement>;
    // Whether `target` implements `iface` and every interface it requires
    [[nodiscard]] auto implements(types::type& target, types::type& iface) -> result<bool>;
    // Why `target` misses a bound `I(Name = T)` whose interface it implements, if it does
    [[nodiscard]] auto unmet_binding(types::type& target, types::type& iface)
        -> result<stdx::option<std::string>>;

  private:
    // Reports what an interface's impl lacks, adds, or declares differently from it
    auto check_conformance(impl_instance& applied) -> void;
    // Which of `builtin`'s comparison interfaces `iface` is, if it is one
    [[nodiscard]] auto comparison_of(const types::type& iface) -> stdx::option<comparison>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
