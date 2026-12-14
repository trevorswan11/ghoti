#include "driver/package/semver.hh"

#include <algorithm>
#include <array>
#include <compare>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/string_utils.hh"

namespace ghoti::package {

namespace {

[[nodiscard]] auto trimmed(std::string_view text) -> std::string_view {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) { text.remove_suffix(1); }
    return text;
}

// A run of digits with no sign and no leading zero beyond a lone `0`
[[nodiscard]] auto number(std::string_view text) -> stdx::option<u64> {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) { return stdx::none; }
    if (!std::ranges::all_of(text, [](char c) { return c >= '0' && c <= '9'; })) {
        return stdx::none;
    }
    return string_utils::parse_int<u64>(text);
}

[[nodiscard]] auto is_identifier(std::string_view text) -> bool {
    return !text.empty() && std::ranges::all_of(text, [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
               c == '-';
    });
}

// `major[.minor[.patch]]` with what follows `-`, and how many of the three numbers were written
struct written_version {
    version exact;
    usize   parts{0};
};

[[nodiscard]] auto parse_written(std::string_view text, bool partial)
    -> stdx::option<written_version> {
    if (const auto build{text.find('+')}; build != std::string_view::npos) {
        text = text.substr(0, build);
    }
    written_version out;
    if (const auto dash{text.find('-')}; dash != std::string_view::npos) {
        out.exact.pre = std::string{text.substr(dash + 1)};
        text          = text.substr(0, dash);
        if (out.exact.pre.empty()) { return stdx::none; }
        for (const auto part : std::views::split(std::string_view{out.exact.pre}, '.')) {
            if (!is_identifier(std::string_view{part.begin(), part.end()})) { return stdx::none; }
        }
    }

    const std::array slots{&out.exact.major, &out.exact.minor, &out.exact.patch};
    for (const auto part : std::views::split(text, '.')) {
        if (out.parts == slots.size()) { return stdx::none; }
        const auto value{number(std::string_view{part.begin(), part.end()})};
        if (!value) { return stdx::none; }
        *slots[out.parts++] = *value;
    }
    if (out.parts == 0 || (!partial && out.parts != slots.size())) { return stdx::none; }
    // Only a whole version can name a pre-release
    if (!out.exact.pre.empty() && out.parts != slots.size()) { return stdx::none; }
    return out;
}

// Pre-release identifiers compare as numbers when both are, and a number sorts before a word
[[nodiscard]] auto compare_pre(std::string_view a, std::string_view b) -> std::strong_ordering {
    if (a.empty() || b.empty()) {
        // A release is after any pre-release of it
        if (a.empty() && b.empty()) { return std::strong_ordering::equal; }
        return a.empty() ? std::strong_ordering::greater : std::strong_ordering::less;
    }
    auto left{std::views::split(a, '.')};
    auto right{std::views::split(b, '.')};
    auto l{left.begin()};
    auto r{right.begin()};
    for (; l != left.end() && r != right.end(); ++l, ++r) {
        const std::string_view x{(*l).begin(), (*l).end()};
        const std::string_view y{(*r).begin(), (*r).end()};
        const auto             nx{number(x)};
        const auto             ny{number(y)};
        if (nx && ny) {
            if (*nx != *ny) { return *nx <=> *ny; }
        } else if (nx || ny) {
            return nx ? std::strong_ordering::less : std::strong_ordering::greater;
        } else if (const auto order{x.compare(y)}; order != 0) {
            return order < 0 ? std::strong_ordering::less : std::strong_ordering::greater;
        }
    }
    if (l == left.end() && r == right.end()) { return std::strong_ordering::equal; }
    return l == left.end() ? std::strong_ordering::less : std::strong_ordering::greater;
}

} // namespace

auto version::parse(std::string_view text) -> stdx::option<version> {
    return parse_written(trimmed(text), false).transform([](written_version&& written) {
        return std::move(written.exact);
    });
}

auto version::to_string() const -> std::string {
    auto text{fmt::format("{}.{}.{}", major, minor, patch)};
    if (!pre.empty()) { text += fmt::format("-{}", pre); }
    return text;
}

auto version::operator<=>(const version& other) const -> std::strong_ordering {
    if (major != other.major) { return major <=> other.major; }
    if (minor != other.minor) { return minor <=> other.minor; }
    if (patch != other.patch) { return patch <=> other.patch; }
    return compare_pre(pre, other.pre);
}

auto requirement::parse(std::string_view text) -> stdx::option<requirement> {
    std::vector<range> all;
    for (const auto piece : std::views::split(text, ',')) {
        auto item{trimmed(std::string_view{piece.begin(), piece.end()})};
        if (item.empty()) { return stdx::none; }

        std::string_view op{"^"};
        for (const std::string_view known : {">=", "<=", ">", "<", "=", "^", "~"}) {
            if (item.starts_with(known)) {
                op = known;
                item.remove_prefix(known.size());
                break;
            }
        }
        const auto written{parse_written(trimmed(item), true)};
        if (!written) { return stdx::none; }
        const auto& at{written->exact};

        // The first version past everything that shares the leading `kept` numbers of `at`
        const auto past{[&](usize kept) -> version {
            if (kept == 0) { return {at.major + 1, 0, 0, {}}; }
            if (kept == 1) { return {at.major, at.minor + 1, 0, {}}; }
            return {at.major, at.minor, at.patch + 1, {}};
        }};
        // How many leading numbers a caret holds still: up to the leftmost that isn't zero
        const auto caret_kept{[&]() -> usize {
            if (at.major != 0 || written->parts == 1) { return 0; }
            if (at.minor != 0 || written->parts == 2) { return 1; }
            return 2;
        }};
        const bool whole{written->parts == 3};
        range      within{.low = at};
        if (op == "^") {
            within.high = past(caret_kept());
        } else if (op == "~") {
            within.high = past(written->parts < 2 ? 0 : 1);
        } else if (op == "=") {
            // `=1.3` is every `1.3.x`
            within.high           = whole ? at : past(written->parts - 1);
            within.high_inclusive = whole;
        } else if (op == ">" && whole) {
            within.low_inclusive = false;
        } else if (op == ">") {
            // `>1.3` starts after every `1.3.x`
            within.low = past(written->parts - 1);
        } else if (op == "<") {
            within = {.low = {}, .high = at};
        } else if (op == "<=") {
            within                = {.low = {}, .high = whole ? at : past(written->parts - 1)};
            within.high_inclusive = whole;
        }
        all.emplace_back(std::move(within));
    }
    if (all.empty()) { return stdx::none; }
    return requirement{std::move(all)};
}

auto requirement::matches(const version& candidate) const -> bool {
    return std::ranges::all_of(all_, [&](const range& within) {
        const auto low{candidate <=> within.low};
        if (low < 0 || (low == 0 && !within.low_inclusive)) { return false; }
        if (!within.high) { return true; }
        const auto high{candidate <=> *within.high};
        return high < 0 || (high == 0 && within.high_inclusive);
    });
}

} // namespace ghoti::package
