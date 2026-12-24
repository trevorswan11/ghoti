#pragma once

#include <string_view>

#include <gsl/span>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "syntax/builtins.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class atomics {
  public:
    explicit atomics(analyzer& a) noexcept : a_{a} {}

    [[nodiscard]] auto builtin_atomic(syntax::builtin_t    which,
                                      gsl::span<const ref> args,
                                      const source&        src) -> result<operand>;

  private:
    using use_site = analyzer::use_site;

  private:
    // The argument at `index`, a variant of the `builtin` module's enum `prelude`
    [[nodiscard]] auto atomic_enum_arg(syntax::builtin_t    which,
                                       gsl::span<const ref> args,
                                       usize                index,
                                       std::string_view     prelude,
                                       std::string_view     what,
                                       const source&        src) -> result<atomic_choice>;

    // Writes a known `value` to the compile-time memory `ptr` names
    [[nodiscard]] auto store_known(const operand& ptr, const operand& value, const source& src)
        -> result<void>;
    // What `op` leaves in a location that held `before` when given `given`, at compile time
    [[nodiscard]] auto rmw_result(std::string_view op,
                                  types::type&     type,
                                  ip::index        before,
                                  ip::index        given,
                                  const source&    src) -> result<operand>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
