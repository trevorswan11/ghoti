#pragma once

#include <array>
#include <string>
#include <string_view>

#include <stdx/option.hh>

#include "compiler/syntax/token_type.hh"

namespace ghoti::syntax {

using keyword_t = typed_identifier;

namespace keywords {

#define GHOTI_KEYWORD(id, spelling, token) constexpr keyword_t id{spelling, token_type_t::token};
#include "ghoti/keyword_names.inc"
#undef GHOTI_KEYWORD

} // namespace keywords

[[nodiscard]] auto get_keyword_opt(std::string_view sv) noexcept -> stdx::option<token_type_t>;
[[nodiscard]] auto get_keyword_opt(token_type_t tt) noexcept -> stdx::option<std::string_view>;

// True when `name` cannot be written as a bare identifier and must use the raw form `@"name"
[[nodiscard]] auto identifier_needs_raw(std::string_view name) noexcept -> bool;

// `name` spelled in ASCII: itself when it already is, otherwise a raw identifier whose
// non-ASCII code points are `\u{...}` escapes. Dumps stay stable whatever the source holds.
[[nodiscard]] auto ascii_spelling(std::string_view name) -> std::string;

// Every reserved word, from the same table
constexpr std::array ALL_KEYWORDS{
#define GHOTI_KEYWORD(id, spelling, token) keywords::id,
#include "ghoti/keyword_names.inc"
#undef GHOTI_KEYWORD
};

constexpr std::array ALL_PRIMITIVES{
    token_type_t::INT_TYPE,
    token_type_t::C_TYPE,
    keywords::ISIZE.type,
    keywords::USIZE.type,
    keywords::F16.type,
    keywords::F32.type,
    keywords::F64.type,
    keywords::F80.type,
    keywords::F128.type,
    keywords::COMPTIME_INT.type,
    keywords::COMPTIME_FLOAT.type,
    keywords::BOOL.type,
    keywords::VOID.type,
};

} // namespace ghoti::syntax
