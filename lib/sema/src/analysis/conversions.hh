#pragma once

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/compilation.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

// `builtin`'s conversion interfaces, each made by a constructor from the other type
class conversions {
  public:
    enum class kind : u8 {
        COERCES, // answered here: whether a value converts with nothing written
        FROM,
        INTO,
        TRY_FROM,
        TRY_INTO,
    };

    // Which of them an interface is, and the type it was made from
    struct made {
        kind                        what;
        gsl::not_null<types::type*> other;
    };

    explicit conversions(compilation& c) noexcept : c_{c} {}

    [[nodiscard]] auto made_as(const types::type& iface) -> stdx::option<made>;
    // Whether a `from` becomes a `to` where one is wanted, by the rules every store follows
    [[nodiscard]] auto coerces(types::type& from, types::type& to) -> result<bool>;
    // Whether the bounds of a body being checked say that `from` becomes a `to`
    [[nodiscard]] auto promised(const types::type& from, types::type& to) -> result<bool>;
    // Whether some type an interface was made from, however deep, is declared in `u`
    [[nodiscard]] auto names_type_of(const types::type& iface, const unit& u) -> bool;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
