#pragma once

#include <string>
#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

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
    // The negative impl by which `target` never implements `iface`, its own or one it requires
    [[nodiscard]] auto denial_of(types::type& target, types::type& iface)
        -> result<stdx::option<denial>>;
    // A note at that impl, for an error saying `target` doesn't implement `iface`
    [[nodiscard]] auto denial_note(types::type& target, types::type& iface)
        -> stdx::option<diagnostic_note>;
    // Why `target` misses a bound `I(Name = T)` whose interface it implements, if it does
    [[nodiscard]] auto unmet_binding(types::type& target, types::type& iface)
        -> result<stdx::option<std::string>>;

  private:
    // Reports what an interface's impl lacks, adds, or declares differently from it
    auto check_conformance(impl_instance& applied) -> void;
    // Reports a negative impl whose claim can never hold
    auto check_negative(impl_instance& applied) -> void;
    // Reports a type that meets two impls taken never to meet, at the impl that let it
    auto report_met_disjoint(types::type&          target,
                             const impl_instance&  first,
                             const impl_instance&  second,
                             const disjoint_proof& proof) -> void;
    // Which of `builtin`'s comparison interfaces `iface` is, if it is one
    [[nodiscard]] auto comparison_of(const types::type& iface) -> stdx::option<comparison>;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
