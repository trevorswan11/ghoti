#pragma once

#include <compare>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::package {

// A semantic version, `1.4.0` or `1.4.0-alpha.2`. Build metadata after `+` is read and dropped
struct version {
    u64 major{0};
    u64 minor{0};
    u64 patch{0};
    // The dot-separated identifiers after `-`, which order a version before its release
    std::string pre{};

    [[nodiscard]] static auto parse(std::string_view text) -> stdx::option<version>;

    [[nodiscard]] auto to_string() const -> std::string;
    // This version without its pre-release part
    [[nodiscard]] auto release() const -> version { return {major, minor, patch, {}}; }

    [[nodiscard]] auto operator<=>(const version& other) const -> std::strong_ordering;
    [[nodiscard]] auto operator==(const version& other) const -> bool = default;
};

// The versions a dependent accepts: `^1.3`, `~1.3.2`, `>=1.0, <2.0`, `=1.4.0`, or `1.3` for `^1.3`
class requirement {
  public:
    [[nodiscard]] static auto parse(std::string_view text) -> stdx::option<requirement>;

    [[nodiscard]] auto matches(const version& candidate) const -> bool;

  private:
    // Versions from `low` up, and below `high` when there is one
    struct range {
        version               low{};
        bool                  low_inclusive{true};
        stdx::option<version> high{};
        bool                  high_inclusive{false};
    };

  private:
    explicit requirement(std::vector<range> all) : all_{std::move(all)} {}

  private:
    // Every range has to hold
    std::vector<range> all_;
};

} // namespace ghoti::package
