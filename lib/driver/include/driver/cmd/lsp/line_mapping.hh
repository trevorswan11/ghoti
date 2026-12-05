#pragma once

#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::lsp {

// How the lines of a text line up with the lines of an edited copy. The lines both start with and
// both end with map to each other, and the lines between, which edits changed, map to none
class line_mapping {
  public:
    [[nodiscard]] static auto between(std::string_view before, std::string_view after)
        -> line_mapping;

    // Whether no line changed
    [[nodiscard]] auto is_identity() const noexcept -> bool;

    // A line of the edited text in the original, unless an edit changed it
    [[nodiscard]] auto to_before(usize line) const noexcept -> stdx::option<usize>;
    // A line of the original text in the edited one, unless an edit changed it
    [[nodiscard]] auto to_after(usize line) const noexcept -> stdx::option<usize>;

  private:
    line_mapping(usize kept_start, usize kept_end, usize before_lines, usize after_lines) noexcept
        : kept_start_{kept_start}, kept_end_{kept_end}, before_lines_{before_lines},
          after_lines_{after_lines} {}

    [[nodiscard]] static auto
    map(usize line, usize from_lines, usize to_lines, usize kept_start, usize kept_end) noexcept
        -> stdx::option<usize>;

  private:
    usize kept_start_;
    usize kept_end_;
    usize before_lines_;
    usize after_lines_;
};

} // namespace ghoti::lsp
