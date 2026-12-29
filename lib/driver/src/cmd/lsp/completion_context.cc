#include "driver/cmd/lsp/completion_context.hh"

#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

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
    case token_type_t::REAL:
    // The start of a region, or of a character still missing its quote
    case token_type_t::REGION: return true;
    case token_type_t::STRING:
    case token_type_t::CHAR:   {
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

// Whether `before` ends with a value, so that an operator after it works on two of them
[[nodiscard]] auto ends_value(gsl::span<const syntax::token_t> before) -> bool {
    if (before.empty()) { return false; }
    switch (before.back().type) {
    case token_type_t::IDENT:
    case token_type_t::RPAREN:
    case token_type_t::RBRACE:
    case token_type_t::CHAR:
    case token_type_t::STRING:
    case token_type_t::INT_2:
    case token_type_t::INT_8:
    case token_type_t::INT_10:
    case token_type_t::INT_16:
    case token_type_t::REAL:     return true;
    case token_type_t::RBRACKET: {
        // `xs[0]` is one, and the `[]` or `[3]` of a type isn't
        usize depth{0};
        for (usize i{before.size()}; i-- > 0;) {
            if (before[i].type == token_type_t::RBRACKET) { ++depth; }
            if (before[i].type == token_type_t::LBRACKET && --depth == 0) {
                return ends_value(before.first(i));
            }
        }
        return false;
    }
    default: return false;
    }
}

// Whether the `+` ending `before` adds a bound, as in `dyn (I + 'a)` and `T: I + 'a`
[[nodiscard]] auto adds_bound(gsl::span<const syntax::token_t> before) -> bool {
    usize depth{0};
    for (usize i{before.size()}; i-- > 0;) {
        switch (before[i].type) {
        case token_type_t::RPAREN: ++depth; break;
        case token_type_t::LPAREN:
            if (depth == 0) {
                return i > 0 && (before[i - 1].type == token_type_t::DYN ||
                                 before[i - 1].type == token_type_t::IMPL);
            }
            --depth;
            break;
        case token_type_t::COLON:
            if (depth == 0) { return true; }
            break;
        case token_type_t::IDENT:
        case token_type_t::DOT:
        case token_type_t::REGION:
        case token_type_t::PLUS:   break;
        default:
            if (depth == 0) { return false; }
        }
    }
    return false;
}

// Whether a `'` right after `before` starts a region some list declares, rather than a character
[[nodiscard]] auto names_region(gsl::span<const syntax::token_t> before,
                                const syntax::token_t&           quote) -> bool {
    if (before.empty()) { return false; }
    // `'b'` is a character wherever it is, where a region's `'` may run on to another's
    if (quote.type == token_type_t::CHAR && quote.slice.size() <= 3) { return false; }
    const auto& last{before.back()};
    const auto  earlier{before.first(before.size() - 1)};
    switch (last.type) {
    case token_type_t::BW_AND:   return !ends_value(earlier);
    case token_type_t::PLUS:     return adds_bound(before);
    // Only a type or a bound follows a `:`
    case token_type_t::COLON:
    case token_type_t::RBRACKET:
    case token_type_t::WHERE:    return true;
    // `<'a, 'b>`, where a value would follow anything but a region
    case token_type_t::COMMA:
        return !earlier.empty() && earlier.back().type == token_type_t::REGION;
    case token_type_t::LT: {
        // `Words<'a>`, which a comparison has spaces around, unless the list declares its own
        const bool joined{last.line == quote.line && last.column + 1 == quote.column};
        return joined && !earlier.empty() && earlier.back().type == token_type_t::IDENT;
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

// Makes `context` an `IMPORT_PATH` whose text runs from `opened`, after the quote, to `cursor`
auto read_import_path(std::string_view    source,
                      usize               opened,
                      usize               cursor,
                      source_location     target,
                      completion_context& context) -> void {
    const auto written{source.substr(opened, cursor - opened)};
    const auto slash{written.rfind('/')};
    const auto part{slash == std::string_view::npos ? 0 : slash + 1};
    context.place         = completion_place::IMPORT_PATH;
    context.import_folder = written.substr(0, part);
    context.word          = written.substr(part);
    context.replaced      = {{target.line, target.column - context.word.size()}, target};
}

// Says what kind of name follows `before`: a type's, a statement's first word, or any other
auto read_name_place(gsl::span<const syntax::token_t> before, completion_context& context) -> void {
    isize depth{0};
    for (const auto& token : before) {
        if (token.type == token_type_t::LBRACE) { ++depth; }
        if (token.type == token_type_t::RBRACE) { --depth; }
    }
    context.top_level = depth <= 0;
    if (before.empty()) {
        context.statement_start = true;
        return;
    }
    const auto last{before.back().type};
    context.import_name     = last == token_type_t::IMPORT;
    context.statement_start = last == token_type_t::SEMICOLON || last == token_type_t::LBRACE ||
                              last == token_type_t::RBRACE;

    // A type follows a `:`, with the `^`, `&mut`, `[]` and `'r` it may open with in between
    auto at{before.size()};
    while (at > 0) {
        const auto type{before[at - 1].type};
        if (type == token_type_t::RBRACKET) {
            while (at > 0 && before[at - 1].type != token_type_t::LBRACKET) { --at; }
            if (at > 0) { --at; }
        } else if (type == token_type_t::CARET || type == token_type_t::CARET_MUT ||
                   type == token_type_t::BW_AND || type == token_type_t::MUT ||
                   type == token_type_t::VOLATILE || type == token_type_t::DYN ||
                   type == token_type_t::IMPL || type == token_type_t::REGION) {
            --at;
        } else {
            break;
        }
    }
    if (at > 0 && before[at - 1].type == token_type_t::COLON) {
        context.place = completion_place::TYPE;
    }
}

// Fields named after `brace`: `.name =` right after `{` or `,` at `brace`'s depth
auto written_entries(gsl::span<const syntax::token_t> before,
                     usize                            brace,
                     completion_context&              context) -> void {
    usize depth{0};
    for (auto i{brace + 1}; i + 3 < before.size(); ++i) {
        const auto type{before[i].type};
        const bool opens{type == token_type_t::LBRACE || type == token_type_t::LPAREN ||
                         type == token_type_t::LBRACKET};
        const bool closes{type == token_type_t::RBRACE || type == token_type_t::RPAREN ||
                          type == token_type_t::RBRACKET};
        if (opens) { ++depth; }
        if (closes && depth > 0) { --depth; }
        const bool starts{before[i - 1].type == token_type_t::LBRACE ||
                          before[i - 1].type == token_type_t::COMMA};
        if (depth == 0 && starts && type == token_type_t::DOT &&
            before[i + 1].type == token_type_t::IDENT &&
            before[i + 2].type == token_type_t::ASSIGN) {
            context.written.emplace_back(before[i + 1].slice);
        }
    }
}

// Makes `context` a `FIELD_NAME` when the `.` ending `before` opens an entry of `Type{ ... }`
auto read_initializer(gsl::span<const syntax::token_t> before, completion_context& context)
    -> void {
    // The bracket still open around the `.`, and whether the `.` starts an entry of it
    std::vector<usize> open;
    for (usize i{0}; i + 1 < before.size(); ++i) {
        switch (before[i].type) {
        case token_type_t::LBRACE:
        case token_type_t::LPAREN:
        case token_type_t::LBRACKET: open.emplace_back(i); break;
        case token_type_t::RBRACE:
        case token_type_t::RPAREN:
        case token_type_t::RBRACKET:
            if (!open.empty()) { open.pop_back(); }
            break;
        default: break;
        }
    }
    const auto leads{before[before.size() - 2].type};
    if (open.empty() || before[open.back()].type != token_type_t::LBRACE ||
        (leads != token_type_t::LBRACE && leads != token_type_t::COMMA)) {
        return;
    }

    // `match (name) {` opens arms, which start with the variants of what `name` is
    const auto brace{open.back()};
    if (brace >= 4 && before[brace - 1].type == token_type_t::RPAREN &&
        before[brace - 2].type == token_type_t::IDENT &&
        before[brace - 3].type == token_type_t::LPAREN &&
        before[brace - 4].type == token_type_t::MATCH) {
        context.match_subject = before[brace - 2].slice;
        return;
    }

    // `base with .{` names the base's fields, which analysis noted on the brace
    if (brace >= 2 && before[brace - 1].type == token_type_t::DOT &&
        before[brace - 2].type == token_type_t::IDENT && before[brace - 2].slice == "with") {
        context.place = completion_place::STRUCT_FIELD;
        written_entries(before, brace, context);
        return;
    }

    // The type is the path right before the brace, unless a `:` makes that a return type
    if (brace == 0 || before[brace - 1].type != token_type_t::IDENT) { return; }
    auto first{brace - 1};
    while (first >= 2 && before[first - 1].type == token_type_t::DOT &&
           before[first - 2].type == token_type_t::IDENT) {
        first -= 2;
    }
    if (first > 0 && before[first - 1].type == token_type_t::COLON) { return; }

    context.place = completion_place::FIELD_NAME;
    for (auto i{first}; i < brace; i += 2) { context.initialized.emplace_back(before[i].slice); }
    written_entries(before, brace, context);
}

// Makes `context` a `STRUCT_FIELD` when `before` ends in the `.|` that opens an entry
auto read_pattern_field(gsl::span<const syntax::token_t> before, completion_context& context)
    -> bool {
    const auto n{before.size()};
    if (n < 3 || before[n - 1].type != token_type_t::BW_OR ||
        before[n - 2].type != token_type_t::DOT) {
        return false;
    }
    const auto& dot{before[n - 2]};
    const auto& bar{before[n - 1]};
    const auto  leads{before[n - 3].type};
    if (bar.line != dot.line || bar.column != dot.column + 1 ||
        (leads != token_type_t::LBRACE && leads != token_type_t::COMMA)) {
        return false;
    }

    context.place = completion_place::STRUCT_FIELD;
    context.dot.emplace(dot.line, dot.column);

    // The brace the entry is in, and the fields its other entries name at its depth
    usize brace{n - 3};
    usize depth{0};
    for (usize i{n - 2}; i-- > 0;) {
        const auto type{before[i].type};
        if (type == token_type_t::RBRACE || type == token_type_t::RPAREN ||
            type == token_type_t::RBRACKET) {
            ++depth;
        } else if (type == token_type_t::LBRACE || type == token_type_t::LPAREN ||
                   type == token_type_t::LBRACKET) {
            if (depth == 0) {
                brace = i;
                break;
            }
            --depth;
        }
    }
    depth = 0;
    for (auto i{brace + 1}; i + 2 < n - 2; ++i) {
        const auto type{before[i].type};
        if (type == token_type_t::LBRACE || type == token_type_t::LPAREN ||
            type == token_type_t::LBRACKET) {
            ++depth;
        }
        if ((type == token_type_t::RBRACE || type == token_type_t::RPAREN ||
             type == token_type_t::RBRACKET) &&
            depth > 0) {
            --depth;
        }
        const bool starts{before[i - 1].type == token_type_t::LBRACE ||
                          before[i - 1].type == token_type_t::COMMA};
        if (depth != 0 || !starts || type != token_type_t::DOT) { continue; }
        // `.name =`, or `.|name|` with the capture's modifier skipped
        if (before[i + 1].type == token_type_t::IDENT &&
            before[i + 2].type == token_type_t::ASSIGN) {
            context.written.emplace_back(before[i + 1].slice);
        } else if (before[i + 1].type == token_type_t::BW_OR) {
            for (auto j{i + 2}; j < n - 2 && j < i + 5; ++j) {
                if (before[j].type == token_type_t::IDENT) {
                    context.written.emplace_back(before[j].slice);
                    break;
                }
            }
        }
    }
    return true;
}

// Whether the tokens before a `.` end `for (...) |...|`, which only `.await` follows
[[nodiscard]] auto follows_for_captures(const std::vector<syntax::token_t>& before) -> bool {
    using enum syntax::token_type_t;
    if (before.size() < 6 || before[before.size() - 2].type != BW_OR) { return false; }
    // Back past the captures to the `|` opening them, then the `)` closing the iterables
    usize at{before.size() - 3};
    while (at > 0 && before[at].type != BW_OR) { --at; }
    if (at == 0 || before[at - 1].type != RPAREN) { return false; }
    usize depth{0};
    for (usize i{at - 1};; --i) {
        if (before[i].type == RPAREN) { ++depth; }
        if (before[i].type == LPAREN && --depth == 0) { return i > 0 && before[i - 1].type == FOR; }
        if (i == 0) { return false; }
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

    // The tokens written before the word say what it follows
    std::vector<syntax::token_t> before;
    syntax::lexer                lexer{source};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        const auto start{static_cast<usize>(token.slice.data() - source.data())};
        if (start >= cursor) { break; }
        // Digits after a `.` are a tuple element's index, a member like any other
        const bool index{token.type == token_type_t::INT_10 && !before.empty() &&
                         before.back().type == token_type_t::DOT};
        const bool quote{token.slice.starts_with('\'') && start + 1 == word_start};
        if (quote && names_region(before, token)) {
            context.place = completion_place::REGION;
            const auto last{before.back().type};
            context.region_bound = last == token_type_t::COLON || last == token_type_t::WHERE ||
                                   last == token_type_t::PLUS;
            --context.replaced.start.column;
            return context;
        }
        if (!index && swallows(token, start, cursor)) {
            context.place = completion_place::NOWHERE;
            const bool quoted{token.slice.front() == '"'};
            if (quoted && !before.empty() && before.back().type == token_type_t::IMPORT) {
                read_import_path(source, start + 1, cursor, target, context);
            }
            return context;
        }
        if (start + token.slice.size() <= word_start) { before.emplace_back(token); }
    }

    if (word_start > 0 && source[word_start - 1] == '@') {
        context.place = completion_place::BUILTIN;
        --context.replaced.start.column;
        return context;
    }
    if (read_pattern_field(before, context)) { return context; }
    if (before.empty() || before.back().type != token_type_t::DOT) {
        read_name_place(before, context);
        return context;
    }

    const auto& dot{before.back()};
    context.dot.emplace(dot.line, dot.column);
    // `t.0.` reads a member of the element `t.0`
    const bool after_index{before.size() > 2 &&
                           before[before.size() - 2].type == token_type_t::INT_10 &&
                           before[before.size() - 3].type == token_type_t::DOT};
    if (before.size() > 1 && (after_index || ends_receiver(before[before.size() - 2]))) {
        const auto span{span_info<syntax::token_t>::get(before[before.size() - 2])};
        context.place = completion_place::MEMBER;
        context.receiver_end.emplace(span.end.line, span.end.column - 1);
        return context;
    }

    context.place              = completion_place::IMPLICIT;
    context.after_for_captures = follows_for_captures(before);
    read_initializer(before, context);
    return context;
}

} // namespace ghoti::lsp
