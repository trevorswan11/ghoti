#pragma once

#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class where {
  public:
    using where_failure = analyzer::where_failure;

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

  private:
    // The failure of `subject: iface`, as the `index` item of a `where` clause
    [[nodiscard]] auto
    unmet_bound(usize index, types::type& subject, types::type& iface, const source& at)
        -> result<stdx::option<where_failure>>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
