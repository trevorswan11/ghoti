#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <functional>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <stdx/assert.hh>
#include <stdx/fixed/hash_table.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>

namespace ghoti::string_utils {

template <usize MaxLen = 32> struct fixed_str {
    std::array<char, MaxLen> data{};
    usize                    len{0};

    constexpr fixed_str() noexcept = default;
    constexpr explicit fixed_str(usize len) noexcept : len{len} {}
    constexpr explicit fixed_str(std::string_view sv) noexcept : fixed_str{sv.size()} {
        ASSERT(sv.size() < MaxLen, "Enum name exceeds buffer size");
        for (usize i{0}; i < sv.size(); ++i) { data[i] = sv[i]; }
    }

    [[nodiscard]] constexpr auto view() const noexcept -> std::string_view {
        return std::string_view{data.data(), len};
    }
    [[nodiscard]] constexpr operator std::string_view() const noexcept { return view(); }
};

template <usize MaxLen = 32>
constexpr auto lowercase_str(std::string_view sv) noexcept -> fixed_str<MaxLen> {
    ASSERT(sv.size() < MaxLen, "Enum name exceeds buffer size");
    fixed_str<MaxLen> str{sv.size()};
    for (usize i{0}; i < sv.size(); ++i) { str.data[i] = stdx::string::to_lower(sv[i]); }
    return str;
}

template <typename Value, usize Size>
using constexpr_map_t =
    stdx::fixed::hash_map<std::string_view, Value, Size, stdx::crc::hash, std::equal_to<>>;

template <typename Value, typename... Entries>
[[nodiscard]] constexpr auto make_constexpr_map(Entries&&... entries) {
    constexpr_map_t<Value, sizeof...(Entries)> map;
    using std::get;
    (map.emplace(get<0>(entries), get<1>(entries)), ...);
    return map;
}

template <usize Size>
using constexpr_set_t =
    stdx::fixed::hash_set<std::string_view, Size, stdx::crc::hash, std::equal_to<>>;

template <typename... Keys> [[nodiscard]] constexpr auto make_constexpr_set(Keys&&... keys) {
    constexpr_set_t<sizeof...(Keys)> set;
    using std::get;
    (set.emplace(keys), ...);
    return set;
}

auto to_u8string(std::string_view s) -> std::u8string;
auto to_utf8(const std::u8string& s) -> std::string;

constexpr auto strip_trailing_cr(std::string& line) -> void {
    if (!line.empty() && line.back() == '\r') { line.pop_back(); }
}

[[nodiscard]] constexpr auto contains_ci(std::string_view haystack, std::string_view needle)
    -> bool {
    return std::ranges::search(haystack, needle, [](char a, char b) {
               return stdx::string::to_lower(a) == stdx::string::to_lower(b);
           }).begin() != haystack.end();
}

[[nodiscard]] constexpr auto starts_with_ci(std::string_view line, std::string_view prefix)
    -> bool {
    return std::ranges::starts_with(
        line, prefix, {}, stdx::string::to_lower, stdx::string::to_lower);
}

[[nodiscard]] constexpr auto ends_with_ci(std::string_view line, std::string_view suffix) -> bool {
    return std::ranges::ends_with(line, suffix, {}, stdx::string::to_lower, stdx::string::to_lower);
}

template <typename Stream> [[nodiscard]] auto read_stream(Stream&& stream) -> std::string {
    return {
        std::istreambuf_iterator<char>(std::forward<Stream>(stream)),
        std::istreambuf_iterator<char>(),
    };
}

// Levenshtein distance, capped
template <usize Cap = 64>
[[nodiscard]] auto edit_distance(std::string_view a, std::string_view b) -> usize {
    std::array<usize, Cap> prev{};
    std::array<usize, Cap> curr{};
    if (a.size() >= prev.size() || b.size() >= prev.size()) { return prev.size(); } // too long
    for (usize j{0}; j <= b.size(); ++j) { prev[j] = j; }
    for (usize i{1}; i <= a.size(); ++i) {
        curr[0] = i;
        for (usize j{1}; j <= b.size(); ++j) {
            const auto cost{a[i - 1] == b[j - 1] ? usize{0} : usize{1}};
            curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost});
        }
        prev = curr;
    }
    return prev[b.size()];
}

// The pieces of `text` between each `delimiter`
[[nodiscard]] auto split(std::string_view text, std::string_view delimiter)
    -> std::vector<std::string_view>;

[[nodiscard]] auto is_alpha(char c) noexcept -> bool;
[[nodiscard]] auto is_digit(char c) noexcept -> bool;
[[nodiscard]] auto is_alnum(char c) noexcept -> bool;
[[nodiscard]] auto is_space(char c) noexcept -> bool;
[[nodiscard]] auto is_word(char c) noexcept -> bool;
[[nodiscard]] auto is_upper(char c) noexcept -> bool;
[[nodiscard]] auto is_lower(char c) noexcept -> bool;
[[nodiscard]] auto is_ascii_identifier(std::string_view token) noexcept -> bool;
[[nodiscard]] auto is_identifier_start(char c) noexcept -> bool;

[[nodiscard]] constexpr auto utf8_width(char c) noexcept -> usize {
    const auto byte{static_cast<u8>(c)};
    if (byte >= 0xF0) { return 4; }
    if (byte >= 0xE0) { return 3; }
    if (byte >= 0xC0) { return 2; }
    return 1;
}

// The suffix that makes a noun counted `count` times plural: "s" unless there is exactly one
[[nodiscard]] constexpr auto plural_suffix(usize count) noexcept -> std::string_view {
    return count == 1 ? "" : "s";
}

// FNV-1a digest
// TODO(tcs): Better algorithm like BLAKE3?
class digest {
  public:
    [[nodiscard]] static constexpr auto of(std::string_view bytes) noexcept -> u64 {
        return digest{}.add(bytes).value();
    }

    constexpr auto add(std::string_view bytes) noexcept -> digest& {
        for (const char c : bytes) {
            state_ ^= static_cast<u8>(c);
            state_ *= 0x100000001b3ULL;
        }
        u64 len = bytes.size();
        for (i32 i = 0; i < 8; ++i) {
            state_ ^= static_cast<u8>(len & 0xffU);
            state_ *= 0x100000001b3ULL;
            len >>= 8;
        }
        return *this;
    }
    [[nodiscard]] constexpr auto value() const noexcept -> u64 { return state_; }

  private:
    u64 state_{0xcbf29ce484222325ULL};
};

template <stdx::NumericIntegral I>
[[nodiscard]] constexpr auto parse_int(std::string_view view, u8 base = 10) noexcept
    -> stdx::option<I> {
    I          i;
    const auto res{std::from_chars(view.cbegin(), view.cend(), i, base)};
    if (res.ec == std::errc{} && res.ptr == view.cend()) { return i; }
    return stdx::none;
}

// How well `name` matches `query`, whose characters must all appear in it in order, ignoring case
[[nodiscard]] auto fuzzy_score(std::string_view name, std::string_view query) noexcept
    -> stdx::option<i64>;

} // namespace ghoti::string_utils
