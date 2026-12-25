#pragma once

#include <string_view>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "support/diagnostic.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Finds members through the `where` and `impl` bounds that hold where a body is written
class bounds {
  public:
    // A method's receiver type, and the interface its bound takes the method from
    struct bounded_receiver {
        gsl::not_null<types::type*> owner;
        gsl::not_null<types::type*> iface;
    };

    explicit bounds(analyzer& a) noexcept : a_{a} {}

    // The bounded type `object` is or points to, when a bound on it has a method `name`
    [[nodiscard]] auto
    receiver_of(const operand& object, std::string_view name, const source& src) const
        -> result<stdx::option<bounded_receiver>>;
    // `T.name`, from a bound on `T` that has it, else as any type's member
    [[nodiscard]] auto member_of(types::type& owner, std::string_view name, const source& src) const
        -> result<operand>;

    // Notes the other method `name` of `owner` on what a failed call reported since `before`
    auto explain_shared_name(types::type&               owner,
                             std::string_view           name,
                             usize                      before,
                             const source&              src,
                             stdx::option<types::type&> through = {}) const -> void;

  private:
    // Where `owner` or an interface's impl has the `name` a call didn't reach
    [[nodiscard]] auto other_method(types::type&               owner,
                                    std::string_view           name,
                                    stdx::option<types::type&> through,
                                    const source&              src) const
        -> result<stdx::option<diagnostic_note>>;
    // The interface a bound on `owner` takes `name` from, reporting two that disagree
    [[nodiscard]] auto
    interface_naming(types::type& owner, std::string_view name, const source& src) const
        -> result<stdx::option<types::type&>>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
