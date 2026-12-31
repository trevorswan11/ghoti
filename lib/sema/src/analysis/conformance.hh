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
    // The declaration of `name` in `n`'s own body, if it has one
    [[nodiscard]] static auto declared_in(const nominal& n, std::string_view name)
        -> stdx::option<decl_id>;
    // Whether an impl takes `name` from its target's body, writing none itself
    [[nodiscard]] auto met_by_body(const impl_instance& applied, std::string_view name) -> bool;
    // Whether the target's own body has all an interface asks for, with the signatures it asks for
    [[nodiscard]] auto met_by_own_methods(impl_instance& applied) -> bool;
    // Reports what the impls applied to `target` get wrong, the first time any is applied
    auto check_impls(types::type&                                   target,
                     stdx::option<types::type&>                     iface,
                     gsl::span<const gsl::not_null<impl_instance*>> applied) -> void;
    // Compares the methods whose types weren't known yet when their impls were checked
    auto check_deferred_twins() -> void;
    // Points at the member `name` of `iface` that a `@cfg` left out, none when it has no such one
    [[nodiscard]] auto gated_member_note(const nominal& iface, std::string_view name) const
        -> stdx::option<diagnostic_note>;
    // Reports a method signature of an interface whose types can't hold their values
    auto check_interface(nominal& iface) -> void;
    // The interfaces `interface : A + B` requires, each reported once if it isn't an interface
    [[nodiscard]] auto interface_requirements(nominal& iface)
        -> gsl::span<const interface_requirement>;
    // The same for one implementing type, which `@This()` in a requirement stands for
    [[nodiscard]] auto requirements_for(nominal& iface, types::type& target)
        -> std::vector<interface_requirement>;
    // The same, and whether `target` lacks what making one of them asks of it, reported if `check`
    [[nodiscard]] auto required_of(nominal& iface, types::type& target, bool check)
        -> required_interfaces;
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
    // Reports `type`, which `iface` requires, unless it's an interface
    [[nodiscard]] auto check_required(nominal& iface, types::type& type, const source& at) -> bool;
    // How a method differs from the one its interface declares
    struct misfit {
        sema::error code;
        std::string message;
    };

    // Compares parameter counts and `self`, which needs neither method's types
    [[nodiscard]] auto shape_misfit(const nominal&          iface,
                                    const interface_method& method,
                                    const module_t&         m,
                                    inst_id                 func) -> stdx::option<misfit>;
    // Compares the types `fn` spells with those the interface asks of `applied`'s target
    [[nodiscard]] auto type_misfit(impl_instance&          applied,
                                   nominal&                iface,
                                   const interface_method& method,
                                   const instance&         fn) -> stdx::option<misfit>;
    // Reports a method the impl writes that the target's own function would meet as well
    auto check_written_twice(impl_instance& applied, const body_method& own) -> void;
    // Warns of a method that borrows from its arguments for longer than its interface says
    auto check_regions(impl_instance&          applied,
                       const nominal&          iface,
                       const interface_method& method,
                       const unit&             u,
                       const source&           at) -> void;
    // Reports what an interface's impl lacks, adds, or declares differently from it
    auto check_conformance(impl_instance& applied) -> void;
    // Reports a negative impl whose claim can never hold
    auto check_negative(impl_instance& applied) -> void;
    // Reports a member the impl writes and its target's body has as well
    auto report_written_twice(const impl_instance& applied,
                              decl_id              written,
                              const unit&          owner,
                              decl_id              own) -> void;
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
