#include "support/string_utils.hh"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/string.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::string_utils {

auto split(std::string_view text, std::string_view delimiter) -> std::vector<std::string_view> {
    std::vector<std::string_view> pieces;
    while (!text.empty()) {
        const auto end{text.find(delimiter)};
        pieces.emplace_back(stdx::string::substr(text, 0, std::min(end, text.size())));
        if (end == std::string_view::npos) { break; }
        text.remove_prefix(end + delimiter.size());
    }

    return pieces;
}

auto to_u8string(std::string_view s) -> std::u8string {
    std::u8string out;
    out.reserve(s.size());
    for (const auto c : s) { out.push_back(static_cast<char8_t>(c)); }
    return out;
}

auto to_utf8(const std::u8string& s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (const auto c : s) { out.push_back(static_cast<char>(c)); }
    return out;
}

auto is_alpha(char c) noexcept -> bool { return std::isalpha(static_cast<u8>(c)); }

auto is_digit(char c) noexcept -> bool { return std::isdigit(static_cast<u8>(c)); }

auto is_alnum(char c) noexcept -> bool { return std::isalnum(static_cast<u8>(c)); }

auto is_space(char c) noexcept -> bool { return std::isspace(static_cast<u8>(c)); }

auto is_word(char c) -> bool {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}
auto is_ascii_identifier(std::string_view token) -> bool {
    if (token.empty() || is_digit(token.front())) { return false; }
    return std::ranges::all_of(token, is_word);
}
auto is_identifier_start(char c) -> bool {
    return c == '@' || c == '_' || std::isalpha(static_cast<unsigned char>(c)) != 0;
}

auto fuzzy_score(std::string_view name, std::string_view query) -> stdx::option<i64> {
    constexpr i64 EXACT{100};
    constexpr i64 AT_START{8};
    constexpr i64 AT_WORD{6};
    constexpr i64 ADJACENT{4};

    using stdx::string::to_lower;
    const auto starts_word{[&](usize i) {
        if (i == 0) { return true; }
        const auto prev{static_cast<u8>(name[i - 1])};
        const auto here{static_cast<u8>(name[i])};
        return prev == '_' || prev == '.' || (std::islower(prev) != 0 && std::isupper(here) != 0);
    }};

    i64   score{0};
    usize at{0};
    usize previous{0};
    for (usize q{0}; q < query.size(); ++q) {
        while (at < name.size() && to_lower(name[at]) != to_lower(query[q])) { ++at; }
        if (at == name.size()) { return stdx::none; }
        if (at == 0) {
            score += AT_START;
        } else if (starts_word(at)) {
            score += AT_WORD;
        }
        if (q > 0 && at == previous + 1) { score += ADJACENT; }
        previous = at++;
    }

    // Of names matching alike, a shorter one leaves less unmatched
    if (name.size() == query.size()) { score += EXACT; }
    return score - static_cast<i64>(name.size() - query.size());
}

} // namespace ghoti::string_utils
