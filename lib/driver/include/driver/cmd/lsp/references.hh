#pragma once

#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Resolves the identifier at `target` to its canonical declaration location
[[nodiscard]] auto definition_location_at(const mod::module_t& module, source_location target)
    -> stdx::option<located_span>;

// The same in the text each file has in `manager`, which a module under a revision may not hold
[[nodiscard]] auto definition_location_at(const mod::module_manager& manager,
                                          const mod::module_t&       module,
                                          source_location target) -> stdx::option<located_span>;

// Every use of each definition in a module graph, found in one pass over its identifiers
class reference_index {
  public:
    explicit reference_index(const mod::module_manager& manager);

    // The references to `definition`, not including the declaration itself, each listed once
    [[nodiscard]] auto uses_of(const located_span& definition) const
        -> gsl::span<const located_span>;

  private:
    ankerl::unordered_dense::map<located_span, std::vector<located_span>, located_span_hash> uses_;
};

// Every reference to `definition` across every module in `manager`, not including the
// declaration itself. A query that asks more than once should build a `reference_index`
[[nodiscard]] auto find_references(const mod::module_manager& manager,
                                   const located_span& definition) -> std::vector<located_span>;

} // namespace ghoti::lsp
