#pragma once

#include <iterator>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "compiler/syntax/trvia.hh"

namespace ghoti::syntax {

class lexer {
  public:
    class iterator {
      public:
        using iterator_category = std::input_iterator_tag;
        using value_type        = token_t;
        using difference_type   = idiff;
        using pointer           = const token_t*;
        using reference         = const token_t&;

      public:
        constexpr iterator(lexer& lexer, const token_t& current_token)
            : lexer_{lexer}, current_token_{current_token} {}

        constexpr auto operator++() -> iterator& {
            current_token_ = lexer_.advance();
            return *this;
        }

        constexpr auto operator*() const noexcept -> reference { return current_token_; }
        constexpr auto operator->() const noexcept -> pointer { return &current_token_; }

        [[nodiscard]] constexpr auto operator==(std::default_sentinel_t) const noexcept -> bool {
            return current_token_.type == token_type_t::END;
        }

      private:
        lexer&  lexer_;
        token_t current_token_;
    };

    class snapshot {
      public:
        constexpr explicit snapshot(const lexer& l) noexcept
            : pos_{l.pos_}, peek_pos_{l.peek_pos_}, current_byte_{l.current_byte_},
              line_no_{l.line_no_}, col_no_{l.col_no_}, after_dot_{l.after_dot_} {}

      private:
        usize pos_;
        usize peek_pos_;
        char  current_byte_;
        usize line_no_;
        usize col_no_;
        bool  after_dot_;

        friend class lexer;
    };

  public:
    lexer() noexcept = default;
    explicit lexer(std::string_view input) noexcept : input_{strip_byte_order_mark(input)} {
        read_character();
    }

    auto reset(std::string_view input = {}) noexcept -> void;
    auto advance() noexcept -> token_t;
    auto advance_enriched() noexcept -> enriched_token;

    auto        begin() noexcept -> iterator { return iterator{*this, advance()}; }
    static auto end() noexcept -> std::default_sentinel_t { return std::default_sentinel; }

  private:
    [[nodiscard]] static constexpr auto strip_byte_order_mark(std::string_view input) noexcept
        -> std::string_view {
        constexpr std::string_view utf8_bom{"\xEF\xBB\xBF"};
        if (input.starts_with(utf8_bom)) { input.remove_prefix(utf8_bom.size()); }
        return input;
    }

    [[nodiscard]] auto at_end() const noexcept -> bool { return pos_ >= input_.size(); }

    auto        scan_token() noexcept -> token_t;
    auto        skip_whitespace() noexcept -> void;
    static auto lu_builtin(std::string_view ident) noexcept -> token_type_t;
    static auto lu_ident(std::string_view ident) noexcept -> token_type_t;

    // Reads n characters from the input stream
    auto               read_character(u8 n = 1) noexcept -> void;
    [[nodiscard]] auto read_operator() const noexcept -> stdx::option<token_t>;
    auto               read_ident(bool builtin) noexcept -> std::string_view;
    auto               read_number() noexcept -> token_t;
    // The digits of a tuple element name, `t.0`, which take no fraction, exponent or suffix
    auto read_element_index() noexcept -> token_t;
    // Consumes an escape sequence's introducer and code, reporting whether ghoti recognizes it
    auto read_escape() noexcept -> bool;
    auto read_string() noexcept -> token_t;

    // Reads a raw identifier `@"..."`, assuming `current_byte_` is looking at the leading `@`.
    auto read_raw_identifier() noexcept -> token_t;
    auto read_multiline_string() noexcept -> token_t;
    auto read_char_literal() noexcept -> token_t;
    auto read_comment() noexcept -> token_t;

    // Sets the lexer to the snapshot, very cheap operation.
    constexpr auto restore(const snapshot& state) noexcept -> void {
        pos_          = state.pos_;
        peek_pos_     = state.peek_pos_;
        current_byte_ = state.current_byte_;
        line_no_      = state.line_no_;
        col_no_       = state.col_no_;
        after_dot_    = state.after_dot_;
    }

  private:
    std::string_view input_;
    usize            pos_{0};
    usize            peek_pos_{0};
    char             current_byte_{0};

    usize line_no_{0};
    usize col_no_{0};

    // Whether the last token was a `.`, so a digit run names a tuple element
    bool after_dot_{false};

    friend class parser;
};

} // namespace ghoti::syntax
