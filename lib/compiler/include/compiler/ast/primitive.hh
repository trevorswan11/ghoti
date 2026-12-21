#pragma once

#include <string_view>
#include <type_traits>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ast/handle.hh"
#include "compiler/syntax/error.hh"
#include "compiler/syntax/token_type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti {

namespace syntax { class parser; } // namespace syntax

namespace ast {

struct string_expr {
    std::string_view          value;
    std::string_view          spelling;
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct int_literal_expr {
    u128                 value{0};
    stdx::option<u16>    width{}; // a `u8`/`i32` suffix's width
    bool                 is_signed{false};
    bool                 is_size{false};
    syntax::numeric_base base{syntax::numeric_base::DECIMAL};
    std::string_view     spelling;
    // A character literal: an untyped code point that defaults to `u21`
    bool is_char{false};
    // Past 128 bits, so `value` is unused and `exact_value` reads the spelling instead
    bool is_big{false};

    // The literal's value, however wide
    [[nodiscard]] auto exact_value() const -> big_int;
    // The literal's value rounded once into `format`
    [[nodiscard]] auto as_float(float_format format = float_format::QUAD) const -> f128;

    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct float_literal_expr {
    f128                       value;
    stdx::option<float_format> suffix{}; // an `f32`/`f64` suffix's format
    std::string_view           spelling;
    std::string_view           mantissa; // the source digits, empty for a synthesized literal

    // The literal rounded once into `format`, straight from its source digits when it has them
    [[nodiscard]] auto value_in(float_format format) const -> f128;

    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

template <typename T> struct is_valued_primitive : std::false_type {};
template <> struct is_valued_primitive<ast::string_expr> : std::true_type {};

// A primitive node with its value embedded in the data
template <typename T>
concept ValuedPrimitive = is_valued_primitive<T>::value;

struct bool_expr {
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct void_expr {
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct undefined_expr {
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct nullptr_expr {
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct unreachable_expr {
    [[nodiscard]] static auto parse(syntax::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// Stands for source a recovering parser could not read, whose error it already reported
struct error_expr {
    // What did read before the error: the `p` of `p.`
    stdx::option<expr_handle> partial{};
};

} // namespace ast

} // namespace ghoti
