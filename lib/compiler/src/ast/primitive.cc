#include "compiler/ast/primitive.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>

#include "compiler/ast/handle.hh"
#include "compiler/syntax/error.hh"
#include "compiler/syntax/parser.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "support/profile.hh"
#include "support/string_utils.hh"

namespace ghoti::ast {

namespace {

// `std::from_chars` has no 128-bit overload so fold digits by hand and flag overflow.
[[nodiscard]] auto parse_u128(std::string_view digits, u32 radix, bool& overflow) noexcept -> u128 {
    constexpr u128 max{~static_cast<u128>(0)};
    u128           value{0};
    for (const char c : digits) {
        if (c == '_') { continue; }
        u32 d{};
        if (c >= '0' && c <= '9') {
            d = static_cast<u32>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = static_cast<u32>(c - 'a') + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = static_cast<u32>(c - 'A') + 10;
        } else {
            overflow = true; // not a digit in any supported base
            return value;
        }
        if (value > (max - d) / radix) {
            overflow = true;
            return value;
        }
        value = value * radix + d;
    }
    return value;
}

[[nodiscard]] auto without_separators(std::string_view digits) -> std::string {
    std::string cleaned;
    cleaned.reserve(digits.size());
    for (const char c : digits) {
        if (c != '_') { cleaned.push_back(c); }
    }
    return cleaned;
}

[[nodiscard]] auto all_digits(std::string_view s) noexcept -> bool {
    return !s.empty() && std::ranges::all_of(s, [](char c) { return c >= '0' && c <= '9'; });
}

[[nodiscard]] auto parse_width(std::string_view s) noexcept -> u32 {
    u64 w{0};
    for (const char c : s) {
        w = w * 10 + static_cast<u64>(c - '0');
        if (w > 0xFFFF) { return 0; }
    }
    return static_cast<u32>(w);
}

struct int_suffix {
    stdx::option<u16> width{};
    bool              is_signed{false};
    bool              is_size{false};
};

[[nodiscard]] auto classify_int_suffix(std::string_view suffix) noexcept
    -> stdx::result<int_suffix, std::string> {
    if (suffix.empty()) { return int_suffix{}; }
    if (suffix == "z" || suffix == "Z") { return int_suffix{.is_signed = true, .is_size = true}; }
    if (suffix == "uz" || suffix == "uZ" || suffix == "Uz" || suffix == "UZ") {
        return int_suffix{.is_signed = false, .is_size = true};
    }

    const char head{suffix.front()};
    const auto rest{stdx::string::substr(suffix, 1)};
    // `u0` is a type, whose one value is `0`
    if (head == 'u' && rest == "0") { return int_suffix{.width = u16{0}, .is_signed = false}; }
    if ((head == 'u' || head == 'i') && all_digits(rest) && rest.front() != '0') {
        const auto width{parse_width(rest)};
        if (width == 0) {
            return stdx::make_err<std::string>("integer literal width must be 1..65535");
        }
        return int_suffix{
            .width = static_cast<u16>(width), .is_signed = head == 'i', .is_size = false};
    }

    if (head == 'l' || head == 'L' || suffix == "ul" || suffix == "uL") {
        return stdx::make_err<std::string>(
            "the 'l'/'L' integer literal suffix is not supported; use an explicit width "
            "like '42i64'");
    } else if (head == 'u' || head == 'i') {
        return stdx::make_err<std::string>("integer literal suffix needs a width, e.g. 42u8");
    } else {
        return stdx::make_err<std::string>("unknown integer literal suffix");
    }
}

// Splits a lexeme into `<prefix><digits>` and a trailing suffix
// The exact value of a literal's digits, skipping `_` separators
[[nodiscard]] auto exact_digits(std::string_view digits, syntax::numeric_base base)
    -> stdx::option<big_int> {
    std::string kept;
    kept.reserve(digits.size());
    for (const char c : digits) {
        if (c != '_') { kept.push_back(c); }
    }
    return big_int::parse(kept, std::to_underlying(base));
}

[[nodiscard]] auto split_int_lexeme(std::string_view lexeme, syntax::numeric_base base)
    -> std::pair<std::string_view, std::string_view> {
    const usize prefix{base == syntax::numeric_base::DECIMAL ? 0UZ : 2UZ};
    const auto  ends_with = [prefix, &lexeme](std::string_view suf) {
        return lexeme.size() >= prefix + suf.size() &&
               string_utils::ends_with_ci(stdx::string::substr(lexeme, lexeme.size() - suf.size()),
                                          suf);
    };

    if (ends_with("uz")) {
        return {stdx::string::substr(lexeme, 0, lexeme.size() - 2),
                stdx::string::substr(lexeme, lexeme.size() - 2)};
    } else if (ends_with("z")) {
        return {stdx::string::substr(lexeme, 0, lexeme.size() - 1),
                stdx::string::substr(lexeme, lexeme.size() - 1)};
    }

    // `u<W>` / `i<W>`: a trailing decimal run preceded by `u`/`i`.
    usize k{lexeme.size()};
    while (k > prefix && lexeme[k - 1] >= '0' && lexeme[k - 1] <= '9') { --k; }
    if (k < lexeme.size() && k > prefix) {
        const char c{static_cast<char>(std::tolower(lexeme[k - 1]))};
        if (c == 'u' || c == 'i') {
            return {stdx::string::substr(lexeme, 0, k - 1), stdx::string::substr(lexeme, k - 1)};
        }
        return {lexeme, {}}; // trailing digits belong to the number
    }

    usize j{lexeme.size()};
    while (j > prefix && std::isalpha(static_cast<u8>(lexeme[j - 1])) &&
           !syntax::digit_in_base(lexeme[j - 1], base)) {
        --j;
    }
    if (j < lexeme.size() && j >= prefix) {
        return {stdx::string::substr(lexeme, 0, j), stdx::string::substr(lexeme, j)};
    }
    return {lexeme, {}};
}

} // namespace

auto int_literal_expr::parse(syntax::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    const auto slice{start_token.slice};

    // A character literal `'x'` is the untyped code point of its one character or escape
    if (start_token.type == syntax::token_type_t::CHAR) {
        const auto inner{stdx::string::substr(slice, 1, slice.size() - 2)};
        u32        value{0};
        usize      count{0};
        for (usize i{0}; i < inner.size(); ++count) {
            if (inner[i] == '\\') {
                const auto scan{syntax::scan_escape(stdx::string::substr(inner, i))};
                if (!scan.error.empty()) {
                    return make_syntax_err(scan.error,
                                           syntax::error::UNKNOWN_CHARACTER_ESCAPE,
                                           start_token.line,
                                           start_token.column + 1 + i);
                }
                if (count == 0) { value = scan.value; }
                i += scan.length;
                continue;
            }
            const auto decoded{syntax::decode_code_point(stdx::string::substr(inner, i))};
            if (!decoded) {
                return make_syntax_err("Character literal is not valid UTF-8",
                                       syntax::error::INVALID_UTF8,
                                       start_token.line,
                                       start_token.column + 1 + i);
            }
            if (count == 0) { value = decoded->value; }
            i += decoded->length;
        }
        if (count != 1) {
            return make_syntax_err(
                fmt::format("Character literal must contain exactly one code point; found {}",
                            count),
                syntax::error::INVALID_CHARACTER_LITERAL,
                start_token);
        }
        return parser.add_expr<int_literal_expr>(start_token,
                                                 int_literal_expr{
                                                     .value     = value,
                                                     .width     = stdx::none,
                                                     .is_signed = false,
                                                     .is_size   = false,
                                                     .base      = syntax::numeric_base::DECIMAL,
                                                     .spelling  = slice,
                                                     .is_char   = true,
                                                 });
    }

    const auto base{
        syntax::token_type::to_base(start_token.type).value_or(syntax::numeric_base::DECIMAL)};
    const auto [digits, suffix]{split_int_lexeme(slice, base)};

    const auto info{classify_int_suffix(suffix)};
    if (!info) {
        return make_syntax_err(
            std::move(info.error()), syntax::error::INVALID_NUMBER_LITERAL, start_token);
    }

    const auto digits_only{base == syntax::numeric_base::DECIMAL ? digits
                                                                 : stdx::string::substr(digits, 2)};
    bool       overflow{false};
    const u128 value{parse_u128(digits_only, std::to_underlying(base), overflow)};
    // Past 128 bits the literal is still exact bc `comptime_int` grows as needed
    if (overflow && !exact_digits(digits_only, base)) {
        return make_syntax_err("Overflow of literal", syntax::error::INTEGER_OVERFLOW, start_token);
    }

    return parser.add_expr<int_literal_expr>(start_token,
                                             int_literal_expr{
                                                 .value     = overflow ? u128{} : value,
                                                 .width     = info->width,
                                                 .is_signed = info->is_signed,
                                                 .is_size   = info->is_size,
                                                 .base      = base,
                                                 .spelling  = slice,
                                                 .is_big    = overflow,
                                             });
}

auto int_literal_expr::exact_value() const -> big_int {
    if (!is_big) { return big_int{value}; }
    const auto digits{split_int_lexeme(spelling, base).first};
    return *exact_digits(
        base == syntax::numeric_base::DECIMAL ? digits : stdx::string::substr(digits, 2), base);
}

auto int_literal_expr::as_float(float_format format) const -> f128 {
    if (!is_big) { return f128::from_uint(value, format); }
    return f128::parse(exact_value().to_string(), format).value;
}

auto float_literal_expr::parse(syntax::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    const auto slice{start_token.slice};

    // Hex digits include `f`, so a hex literal's suffix can only follow its `p` exponent
    const bool hex{slice.size() > 1 && (slice[1] == 'x' || slice[1] == 'X')};
    const auto suffix_search{hex ? slice.find_first_of("pP") : 0};

    // Trailing `f<width>` suffix, if any.
    std::string_view           mantissa{slice};
    stdx::option<float_format> format;
    if (const auto pos{slice.find_last_of("fF")}; pos != std::string_view::npos &&
                                                  suffix_search != std::string_view::npos &&
                                                  pos > suffix_search) {
        const auto ws{stdx::string::substr(slice, pos + 1)};
        if (ws.empty() || !all_digits(ws)) {
            return make_syntax_err(
                "float literal suffix needs a width, e.g. 1.0f32; valid widths are 16/32/64/80/128",
                syntax::error::FLOAT_OVERFLOW,
                start_token);
        }
        static constexpr std::array<std::string_view, 5> valid{"16", "32", "64", "80", "128"};
        if (std::ranges::find(valid, ws) == valid.end()) {
            return make_syntax_err("invalid float literal width; valid widths are 16/32/64/80/128",
                                   syntax::error::FLOAT_OVERFLOW,
                                   start_token);
        }
        format = [&] {
            switch (parse_width(ws)) {
            case 16: return float_format::HALF;
            case 32: return float_format::SINGLE;
            case 64: return float_format::DOUBLE;
            case 80: return float_format::X87;
            default: return float_format::QUAD;
            }
        }();
        mantissa = stdx::string::substr(slice, 0, pos);
    }

    // A `.` is always followed by a digit, so `1.e5` is written `1.0e5`, as `1.` is `1.0`
    if (const auto dot{mantissa.find('.')};
        dot != std::string_view::npos &&
        (dot + 1 >= mantissa.size() || !std::isxdigit(static_cast<u8>(mantissa[dot + 1])) ||
         (!hex && !std::isdigit(static_cast<u8>(mantissa[dot + 1]))))) {
        return make_syntax_err("A '.' in a number needs a digit after it, as in `1.0e5`",
                               syntax::error::INVALID_NUMBER_LITERAL,
                               start_token);
    }

    // An integer suffix can't follow a float, which keeps its own `f<width>` suffix
    if (!hex && mantissa.find_first_of("uUiIzZ") != std::string_view::npos) {
        return make_syntax_err("A float literal can't take an integer suffix; use a float suffix "
                               "like `f32`, or write an integer",
                               syntax::error::INVALID_NUMBER_LITERAL,
                               start_token);
    }

    const auto parsed{f128::parse(without_separators(mantissa))};
    switch (parsed.status) {
    // A literal past quad's range keeps its rounded infinity or zero
    case float_parse_status::OK:
    case float_parse_status::TOO_SMALL:
    case float_parse_status::TOO_LARGE: break;
    case float_parse_status::MALFORMED:
        return make_syntax_err("Overflow of literal", syntax::error::DOUBLE_OVERFLOW, start_token);
    }

    return parser.add_expr<float_literal_expr>(start_token,
                                               float_literal_expr{
                                                   .value    = parsed.value,
                                                   .suffix   = format,
                                                   .spelling = slice,
                                                   .mantissa = mantissa,
                                               });
}

auto float_literal_expr::value_in(float_format format) const -> f128 {
    if (mantissa.empty() || format == float_format::QUAD) { return value.round_to(format); }
    return f128::parse(without_separators(mantissa), format).value;
}

auto bool_expr::parse(syntax::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    return parser.add_expr<bool_expr>(parser.get_current_token());
}

auto void_expr::parse(syntax::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    TRY(parser.expect_peek(syntax::token_type_t::RBRACE));
    return parser.add_expr<void_expr>(start_token);
}

auto undefined_expr::parse(syntax::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    return parser.add_expr<undefined_expr>(parser.get_current_token());
}

auto nullptr_expr::parse(syntax::parser& parser) -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    return parser.add_expr<nullptr_expr>(parser.get_current_token());
}

auto unreachable_expr::parse(syntax::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    return parser.add_expr<unreachable_expr>(parser.get_current_token());
}

} // namespace ghoti::ast
