#include "driver/cmd/lsp/completion_context.hh"

#include <string_view>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

using syntax::token_type_t;

// Whether a position at `cursor` is inside `token`, which starts at `start`, with nothing to name
[[nodiscard]] auto swallows(const syntax::token_t& token, usize start, usize cursor) -> bool {
    const auto end{start + token.slice.size()};
    if (cursor <= start || cursor > end) { return false; }
    switch (token.type) {
    case token_type_t::COMMENT:
    case token_type_t::DOC_COMMENT:
    case token_type_t::MODULE_DOC_COMMENT:
    case token_type_t::MULTILINE_STRING:
    case token_type_t::INT_2:
    case token_type_t::INT_8:
    case token_type_t::INT_10:
    case token_type_t::INT_16:
    case token_type_t::REAL:               return true;
    case token_type_t::STRING:
    case token_type_t::CHAR:               {
        // Right after the closing quote is outside, and an unclosed literal runs to its end
        const char quote{token.slice.front()};
        const bool closed{token.slice.size() > 1 && token.slice.back() == quote};
        return cursor < end || !closed;
    }
    case token_type_t::ILLEGAL: {
        // A literal the lexer gave up on, such as a string still missing its closing quote
        const char first{token.slice.front()};
        return first == '"' || first == '\'' || (first >= '0' && first <= '9');
    }
    default: return false;
    }
}

// Whether a `.` written after `token` reads a member of what `token` ends
[[nodiscard]] auto ends_receiver(const syntax::token_t& token) -> bool {
    switch (token.type) {
    case token_type_t::IDENT:
    case token_type_t::RPAREN:
    case token_type_t::RBRACKET:
    case token_type_t::RBRACE:
    case token_type_t::QUESTION:
    case token_type_t::BANG:
    case token_type_t::STRING:   return true;
    default:                     return false;
    }
}

} // namespace

auto completion_context_at(std::string_view source, source_location target) -> completion_context {
    PROFILE_FUNCTION();
    const auto cursor{offset_of(source, target)};
    auto       word_start{cursor};
    while (word_start > 0 && is_word_char(source[word_start - 1])) { --word_start; }

    completion_context context{
        .place    = completion_place::NAME,
        .word     = source.substr(word_start, cursor - word_start),
        .replaced = {{target.line, target.column - (cursor - word_start)}, target},
    };

    // The two tokens written before the word say what it follows
    stdx::option<syntax::token_t> last, before_last;
    syntax::lexer                 lexer{source};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        const auto start{static_cast<usize>(token.slice.data() - source.data())};
        if (start >= cursor) { break; }
        if (swallows(token, start, cursor)) {
            context.place = completion_place::NOWHERE;
            return context;
        }
        if (start + token.slice.size() > word_start) { continue; }
        before_last = last;
        last        = token;
    }

    if (word_start > 0 && source[word_start - 1] == '@') {
        context.place = completion_place::BUILTIN;
        --context.replaced.start.column;
    } else if (last && last->type == token_type_t::DOT) {
        const bool receiver{before_last && ends_receiver(*before_last)};
        context.place = receiver ? completion_place::MEMBER : completion_place::IMPLICIT;
        if (receiver) {
            const auto span{span_info<syntax::token_t>::get(*before_last)};
            context.receiver_end.emplace(span.end.line, span.end.column - 1);
        }
    }

    return context;
}

} // namespace ghoti::lsp
