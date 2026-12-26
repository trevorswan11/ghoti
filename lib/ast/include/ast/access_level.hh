#pragma once

#include <string_view>

#include <stdx/types.hh>

#include "syntax/token_type.hh"

namespace ghoti::ast {

// How far from its file a name can be used, each level reaching everything the one before does
enum class access_level : u8 {
    FILE,
    MODULE,  // `pub(mod)`: the folder of the nearest `mod.gh`, and what is below it
    PACKAGE, // `pub(package)`
    EVERYWHERE,
};

// A `pub` name's node carries its level in place of its token type
[[nodiscard]] constexpr auto access_of(syntax::token_type_t mark) noexcept -> access_level {
    switch (mark) {
    case syntax::token_type_t::PUBLIC:         return access_level::EVERYWHERE;
    case syntax::token_type_t::PUBLIC_MODULE:  return access_level::MODULE;
    case syntax::token_type_t::PUBLIC_PACKAGE: return access_level::PACKAGE;
    default:                                   return access_level::FILE;
    }
}

// The token type that marks a name `level`, `IDENT` for one only its file can use
[[nodiscard]] constexpr auto mark_of(access_level level) noexcept -> syntax::token_type_t {
    switch (level) {
    case access_level::MODULE:     return syntax::token_type_t::PUBLIC_MODULE;
    case access_level::PACKAGE:    return syntax::token_type_t::PUBLIC_PACKAGE;
    case access_level::EVERYWHERE: return syntax::token_type_t::PUBLIC;
    case access_level::FILE:       break;
    }
    return syntax::token_type_t::IDENT;
}

// What is written before the name, a space after it, and nothing for one its file keeps
[[nodiscard]] constexpr auto access_prefix(access_level level) noexcept -> std::string_view {
    switch (level) {
    case access_level::MODULE:     return "pub(mod) ";
    case access_level::PACKAGE:    return "pub(package) ";
    case access_level::EVERYWHERE: return "pub ";
    case access_level::FILE:       break;
    }
    return {};
}

} // namespace ghoti::ast
