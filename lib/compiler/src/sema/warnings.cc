#include "compiler/sema/warnings.hh"

#include <algorithm>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"

namespace ghoti::sema {

auto warning_family(error code) noexcept -> stdx::option<std::string_view> {
    const auto found{std::ranges::find(WARNINGS, code, &warning_info::code)};
    if (found == WARNINGS.end()) { return stdx::none; }
    return found->family;
}

auto parse_warning_level(std::string_view name) noexcept -> stdx::option<warning_level> {
    if (name == "warn") { return warning_level::WARN; }
    if (name == "error") { return warning_level::DENY; }
    if (name == "ignore") { return warning_level::ALLOW; }
    return stdx::none;
}

auto warning_levels::of(error code) const noexcept -> warning_level {
    const auto found{std::ranges::find(WARNINGS, code, &warning_info::code)};
    if (found == WARNINGS.end()) { return warning_level::WARN; }
    return levels_[static_cast<usize>(found - WARNINGS.begin())];
}

auto warning_levels::set(std::string_view family, warning_level level) noexcept -> bool {
    if (family == ALL_WARNINGS) {
        levels_.fill(level);
        return true;
    }
    const auto found{std::ranges::find(WARNINGS, family, &warning_info::family)};
    if (found == WARNINGS.end()) { return false; }
    levels_[static_cast<usize>(found - WARNINGS.begin())] = level;
    return true;
}

} // namespace ghoti::sema
