#pragma once

#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::mod {

// The bytes a changed body's braces span in a module's old text and in its new
struct moved_body {
    usize old_start;
    usize old_end;
    usize new_start;
    usize new_end;
};

// A token both texts hold outside the changed bodies, by where it starts in each
struct kept_token {
    usize old_start;
    usize new_start;
    usize size;
};

// Carries locations in a module's old text to its new one.
//
// Outside some bodies the two hold the same tokens, though comments and spacing may differ
class text_shift {
  public:
    // `bodies` and `kept` in source order. Both texts must outlive the shift
    text_shift(const source_file&      before,
               const source_file&      after,
               std::vector<moved_body> bodies,
               std::vector<kept_token> kept)
        : before_{&before}, after_{&after}, bodies_{std::move(bodies)}, kept_{std::move(kept)} {}

    // None for a location inside a changed body
    [[nodiscard]] auto to_after(source_location at) const -> stdx::option<source_location>;
    // None when either end is inside a changed body. A span around a whole body carries over
    [[nodiscard]] auto to_after(source_span span) const -> stdx::option<source_span>;

    // Whether a byte of the old text, or of the new, is inside a changed body
    [[nodiscard]] auto in_old_body(usize offset) const noexcept -> bool;
    [[nodiscard]] auto in_new_body(usize offset) const noexcept -> bool;

  private:
    // The new offset of an old one, where `is_end` lets it sit on a body's closing edge
    [[nodiscard]] auto shifted(usize offset, bool is_end) const noexcept -> stdx::option<usize>;

  private:
    gsl::not_null<const source_file*> before_;
    gsl::not_null<const source_file*> after_;
    std::vector<moved_body>           bodies_;
    std::vector<kept_token>           kept_;
};

} // namespace ghoti::mod
