#include "driver/cmd/lsp/line_mapping.hh"

#include <algorithm>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

namespace ghoti::lsp {

namespace {

// Each line of `text`, its line break included, so a missing final break counts as a change
[[nodiscard]] auto lines_of(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> lines;
    usize                         start{0};
    while (start < text.size()) {
        const auto end{text.find('\n', start)};
        const auto next{end == std::string_view::npos ? text.size() : end + 1};
        lines.emplace_back(stdx::string::substr(text, start, next - start));
        start = next;
    }
    return lines;
}

} // namespace

auto line_mapping::between(std::string_view before, std::string_view after) -> line_mapping {
    PROFILE_FUNCTION();
    const auto old_lines{lines_of(before)};
    const auto new_lines{lines_of(after)};
    const auto shorter{std::min(old_lines.size(), new_lines.size())};

    usize kept_start{0};
    while (kept_start < shorter && old_lines[kept_start] == new_lines[kept_start]) { ++kept_start; }
    usize kept_end{0};
    while (kept_start + kept_end < shorter && old_lines[old_lines.size() - 1 - kept_end] ==
                                                  new_lines[new_lines.size() - 1 - kept_end]) {
        ++kept_end;
    }
    return line_mapping{kept_start, kept_end, old_lines.size(), new_lines.size()};
}

auto line_mapping::is_identity() const noexcept -> bool {
    return kept_start_ == before_lines_ && before_lines_ == after_lines_;
}

auto line_mapping::to_before(usize line) const noexcept -> stdx::option<usize> {
    return map(line, after_lines_, before_lines_, kept_start_, kept_end_);
}

auto line_mapping::to_after(usize line) const noexcept -> stdx::option<usize> {
    return map(line, before_lines_, after_lines_, kept_start_, kept_end_);
}

auto line_mapping::map(usize line,
                       usize from_lines,
                       usize to_lines,
                       usize kept_start,
                       usize kept_end) noexcept -> stdx::option<usize> {
    // Unchanged text maps every position, the one past its last line break included
    if (line < kept_start || (kept_start == from_lines && from_lines == to_lines)) { return line; }
    if (line < from_lines && line + kept_end >= from_lines) { return line + to_lines - from_lines; }
    return stdx::none;
}

} // namespace ghoti::lsp
