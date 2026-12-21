#pragma once

#include "compiler/sema/analysis/analyzer.hh"

namespace ghoti::sema::analysis {

class bounded_bodies {
  public:
    explicit bounded_bodies(analyzer& a) noexcept : a_{a} {}

    // Analyzes a bounded generic's body over stand-ins for its where-bounded type parameters
    [[nodiscard]] auto check_bounded_body(generic_fn& g) -> result<void>;
    // A method call on a stand-in, through its bounds' signatures; none when it isn't one
    [[nodiscard]] auto call_stand_in(const operand&            object,
                                     std::string_view          name,
                                     gsl::span<const ref>      args,
                                     const source&             src,
                                     stdx::option<sema::type&> through = {})
        -> result<stdx::option<operand>>;
    // Reports a field read on a stand-in, which its bounds never give
    [[nodiscard]] auto stand_in_field(sema::type& object, std::string_view name, const source& src)
        -> result<void>;
    // A binary operator with a stand-in operand, none when neither side is one
    [[nodiscard]] auto
    stand_in_binary(tag t, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // Reports a use of a stand-in its bounds don't allow, with a note at the bound and a fix
    [[nodiscard]] auto exceeds_bounds(const sema::type&         stand_in,
                                      std::string               message,
                                      const source&             src,
                                      stdx::option<std::string> needed = stdx::none)
        -> stdx::err<stop>;
    // A runtime value of `type` the check knows nothing about, as a stand-in's method returns
    [[nodiscard]] auto opaque_value(sema::type& type) -> operand;
    // Checks a default wrapper's body over stand-ins, reporting at the call that left defaults off
    [[nodiscard]] auto follow_default_wrapper(generic_fn&     g,
                                              generic_binding binding,
                                              const source&   src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
