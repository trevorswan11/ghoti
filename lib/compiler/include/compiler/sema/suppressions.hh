#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"

namespace ghoti::sema {

// The family a warning's `NOLINT` names it by: `unused`, `deprecated`, `aliased-capture`
[[nodiscard]] auto warning_family(error code) noexcept -> stdx::option<std::string_view>;

// The warnings a file's `NOLINT` comments leave out, line by line:
// - `// NOLINT(unused)` on a line, `// NOLINTNEXTLINE(unused)` on the line above it
// - `// NOLINTBEGIN(unused)` through `// NOLINTEND(unused)` for every line between
// - several families comma-separated, and bare `NOLINT` for every warning
class suppressions {
  public:
    // Reads the comments of `source`
    [[nodiscard]] static auto of(std::string_view source) -> suppressions;

    // Whether the warning `code` on the 0-indexed `line` is left out
    [[nodiscard]] auto suppresses(usize line, error code) const -> bool;

    [[nodiscard]] auto empty() const noexcept -> bool { return ranges_.empty(); }

  private:
    struct range {
        usize                    first;
        usize                    last;
        std::vector<std::string> families; // empty for every warning
    };

  private:
    std::vector<range> ranges_;
};

} // namespace ghoti::sema
