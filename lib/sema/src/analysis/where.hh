#pragma once

#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class where {
  public:
    explicit where(analyzer& a) noexcept : a_{a} {}

    // The first item of `items` this analysis, with its parameters bound, doesn't satisfy
    [[nodiscard]] auto failed_where_item(gsl::span<const where_check> items)
        -> result<stdx::option<where_failure>>;
    // The types a `where` item's subject names: one, or each of a pack's as `Ts...` does
    [[nodiscard]] auto where_subjects(gsl::span<const inst_id> subject, const source& at)
        -> result<std::vector<gsl::not_null<types::type*>>>;
    // What each `Type: Interface` item says of these parameters, once the clause holds
    [[nodiscard]] auto held_bounds(gsl::span<const where_check> items)
        -> result<std::vector<held_bound>>;
    // Whether a requirement being read already gives the bound `failed` lacks
    [[nodiscard]] auto is_given(const where_failure& failed) const -> bool;
    // Reports at `src` the use of `name`, declared in `owner`, whose clause fails, then `more`
    auto report_unmet(const where_failure&         failed,
                      std::string_view             name,
                      const unit&                  owner,
                      const source&                src,
                      std::vector<diagnostic_note> more = {}) -> stdx::err<stop>;
    // Reports a use of `fn` at `src` when its type doesn't meet the method's clause
    [[nodiscard]] auto require_met(const instance& fn, const source& src) -> result<void>;

  private:
    // `read` of the clause, reported if it reads a parameter that only the running program has
    template <typename T> [[nodiscard]] auto known(result<T> read, const source& at) -> result<T> {
        if (read || read.error() != stop::RUNTIME) { return read; }
        return a_.comp_.report_runtime_need(
            a_.u_,
            at,
            sema::error::COMPTIME_EVALUATION_FAILED,
            "A `where` clause is checked at compile time, so it can't read a runtime parameter; "
            "its type is `@TypeOf(...)`");
    }
    // The failure of `subject: iface`, as the `index` item of a `where` clause
    [[nodiscard]] auto
    unmet_bound(usize index, types::type& subject, types::type& iface, const source& at)
        -> result<stdx::option<where_failure>>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
