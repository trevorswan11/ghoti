#pragma once

#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

namespace comp {

class revisions {
  public:
    using revision = compilation::revision;

    explicit revisions(compilation& c) noexcept : c_{c} {}

    // Lines `revised`'s units up with their old ones. False when one doesn't fit
    [[nodiscard]] auto add_revision(const body_revision& revised) -> bool;
    // Analyzes the changed bodies of `rev` as the functions the parent made of them
    auto analyze_revision(const revision& rev) -> void;

  private:
    using placed_decl = compilation::placed_decl;

  private:
    // Where a declaration is written now: in the unit revising `u`, when it still writes it
    [[nodiscard]] auto current_of(const unit& u, decl_id decl) const -> placed_decl;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
