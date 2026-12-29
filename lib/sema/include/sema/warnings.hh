#pragma once

#include <array>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "module/sema/error.hh"

namespace ghoti::sema {

// How a warning is reported: as a warning, as an error, or not at all
enum class warning_level : u8 {
    WARN,
    DENY,
    ALLOW,
};

// A warning, the family `-W` and `NOLINT` name it by, and what it is about
struct warning_info {
    error            code;
    std::string_view family;
    std::string_view summary;
};

// Every warning the compiler gives
inline constexpr std::array WARNINGS{
    warning_info{error::UNUSED_DECLARATION,
                 "unused",
                 "a local, parameter, private declaration or import nothing uses"},
    warning_info{error::UNUSED_MUT, "unused-mut", "a `mut` binding nothing writes to"},
    warning_info{error::REDUNDANT_DROP,
                 "redundant-drop",
                 "a `defer std.drop(move x)` of a local its scope drops by itself"},
    warning_info{error::DEPRECATED_USE, "deprecated", "a use of a `@[deprecated]` declaration"},
    warning_info{error::ALIASED_MUTABLE_CAPTURE,
                 "aliased-capture",
                 "a match that lists one place twice and captures it by `&mut`"},
    warning_info{error::HIDDEN_MODULE,
                 "hidden-module",
                 "an `import name;` whose library hides the folder `name` beside the file"},
    warning_info{error::BORROW_OUTLIVED,
                 "regions",
                 "a borrow used or returned after what it borrows is gone"},
    warning_info{error::UNDECLARED_OUTLIVES,
                 "regions",
                 "a body that returns or keeps a borrow its signature says nothing of"},
    warning_info{error::MISSING_REGION, "regions", "a field that borrows and names no region"},
    warning_info{error::UNMARKED_INVALIDATES,
                 "regions",
                 "a function that ends borrows of what an argument holds and doesn't say so"},
    warning_info{
        error::LENT_TO_THREAD, "regions", "a use of what another thread was lent and may be using"},
    warning_info{error::RACY_GLOBAL,
                 "regions",
                 "a mutable global that code given to another thread reaches"},
};

// The family that stands for every warning
inline constexpr std::string_view ALL_WARNINGS{"all"};

// The family a warning's `-W` and `NOLINT` name it by
[[nodiscard]] auto warning_family(error code) noexcept -> stdx::option<std::string_view>;
// `warn`, `error` or `ignore`
[[nodiscard]] auto parse_warning_level(std::string_view name) noexcept
    -> stdx::option<warning_level>;

// How each warning is reported, every one a warning until it is set
class warning_levels {
  public:
    [[nodiscard]] auto of(error code) const noexcept -> warning_level;

    // Sets `family`, or every warning for `all`. False for a family there isn't
    [[nodiscard]] auto set(std::string_view family, warning_level level) noexcept -> bool;

    [[nodiscard]] auto operator==(const warning_levels&) const noexcept -> bool = default;

  private:
    std::array<warning_level, WARNINGS.size()> levels_{};
};

} // namespace ghoti::sema
