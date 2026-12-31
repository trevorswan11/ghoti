#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"

namespace ghoti::sema::analysis {

// Fills in the defaults that run code for a call that leaves them off
class default_args {
  public:
    explicit default_args(analyzer& a) noexcept : a_{a} {}

    // Runs the defaults the helper being analyzed fills in, and calls what it stands for
    [[nodiscard]] auto run_helper() -> result<void>;
    // Reports a default that doesn't fit the function being analyzed, though no call may use it
    auto check_unused() -> void;

  private:
    // Binds each parameter left off to its default
    [[nodiscard]] auto bind_defaults(gsl::span<const inst_id> params) -> result<void>;
    // Calls the function the helper is for with every parameter
    [[nodiscard]] auto call_target(instance&                target,
                                   gsl::span<const inst_id> params,
                                   const source&            src) -> result<operand>;
    // Calls the method the helper is for through the `dyn` it was given
    [[nodiscard]] auto call_method(gsl::span<const inst_id> params, const source& src)
        -> result<operand>;
    // Whether what runs in `body` lends something that ends with the helper
    [[nodiscard]] auto lends_own(gsl::span<const inst_id> body) const -> bool;
    // Whether `value` is known at compile time, as a literal of what is all known is
    [[nodiscard]] auto is_known(ref value) const -> bool;
    // Whether the place `named` is in a value of the helper's own, which nothing else holds
    [[nodiscard]] auto is_own(ref named) const -> bool;

  private:
    analyzer& a_;
};

namespace comp {

class default_args {
  public:
    explicit default_args(compilation& c) noexcept : c_{c} {}

    // What a call of `target` with its first `given` parameters goes to, none without the defaults
    [[nodiscard]] auto helper_for(instance& target, usize given, const unit& u, const source& src)
        -> result<stdx::option<instance&>>;
    // The same for the method `target` of the impl `applied`, whose interface has the defaults
    [[nodiscard]] auto helper_of(impl_instance&          applied,
                                 const interface_method& method,
                                 instance&               target,
                                 usize                   given,
                                 const unit&             u,
                                 const source&           src) -> result<stdx::option<instance&>>;
    // What a call of `method` through a `dyn` goes to, by the types it takes and gives
    [[nodiscard]] auto helper_through(nominal&                                 iface,
                                      const interface_method&                  method,
                                      std::vector<gsl::not_null<types::type*>> params,
                                      types::type&                             ret,
                                      member_context                           member) -> instance&;
    // The parameters that the default of each one `helper` fills in reads, by their places
    [[nodiscard]] static auto reads(const instance& helper) -> std::vector<std::vector<usize>>;

  private:
    // The helper made for `target` already, called as one of `like`
    [[nodiscard]] auto        known_helper(const instance&  target,
                                           std::string_view like,
                                           usize            given) const -> stdx::option<instance&>;
    [[nodiscard]] static auto symbol_of(std::string_view like, usize given) -> std::string;
    // Makes the function of `like` that takes the first `slots` parameters and fills in the rest
    [[nodiscard]] auto make(instance like, usize given, usize slots, types::type& ret) -> instance&;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
