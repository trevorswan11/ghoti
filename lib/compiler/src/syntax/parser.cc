#include "compiler/syntax/parser.hh"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/enum.hh>
#include <stdx/fixed/enum_map.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/syntax/error.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/precedence.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "support/diagnostic.hh"

namespace ghoti::syntax {

namespace {

// The first malformed escape in a literal, reported at the escape rather than the literal
[[nodiscard]] auto malformed_escape(const token_t& token, usize opener_len)
    -> stdx::option<diagnostic> {
    const auto slice{token.slice};
    usize      line{token.line};
    usize      column{token.column};
    for (usize i{0}; i < slice.size();) {
        if (i >= opener_len && slice[i] == '\\') {
            const auto scan{scan_escape(stdx::string::substr(slice, i))};
            if (!scan.error.empty()) {
                return diagnostic{scan.error, error::UNKNOWN_CHARACTER_ESCAPE, line, column};
            }
            i += scan.length;
            column += scan.length;
            continue;
        }
        if (slice[i] == '\n') {
            ++line;
            column = 0;
        } else {
            ++column;
        }
        ++i;
    }
    return stdx::none;
}

// The slice's shape reliably tells which lexer failure produced an ILLEGAL token.
[[nodiscard]] auto describe_illegal_token(const token_t& token) -> stdx::option<diagnostic> {
    if (token.type != token_type_t::ILLEGAL || token.slice.empty()) { return stdx::none; }
    const auto slice{token.slice};
    const auto closed_by_quote{
        [&](usize opener_len) { return slice.size() > opener_len && slice.ends_with('"'); }};

    switch (slice.front()) {
    case '"':
        if (closed_by_quote(1)) {
            if (!is_valid_utf8(slice)) {
                return diagnostic{"String literal is not valid UTF-8", error::INVALID_UTF8, token};
            }
            if (auto escape{malformed_escape(token, 1)}) { return escape; }
            return diagnostic{"Invalid escape sequence in string literal",
                              error::UNKNOWN_CHARACTER_ESCAPE,
                              token};
        }
        return diagnostic{"Unterminated string literal", error::UNTERMINATED_STRING, token};
    case '\'':
        return diagnostic{
            "Invalid or unterminated character literal", error::INVALID_CHARACTER_LITERAL, token};
    case '@':
        if (slice.size() > 1 && slice[1] != '"') {
            return diagnostic{
                fmt::format("Unknown builtin '{}'", slice), error::UNKNOWN_BUILTIN, token};
        }
        if (!slice.starts_with("@\"")) { break; }
        if (closed_by_quote(2)) {
            if (!is_valid_utf8(slice)) {
                return diagnostic{"Raw identifier is not valid UTF-8", error::INVALID_UTF8, token};
            }
            if (auto escape{malformed_escape(token, 2)}) { return escape; }
            return diagnostic{"Invalid escape sequence in raw identifier",
                              error::UNKNOWN_CHARACTER_ESCAPE,
                              token};
        }
        return diagnostic{"Unterminated raw identifier", error::UNTERMINATED_RAW_IDENTIFIER, token};
    case '\\':
        if (slice.starts_with("\\\\")) {
            return diagnostic{
                "Multiline string literal is not valid UTF-8", error::INVALID_UTF8, token};
        }
        break;
    default:
        if (std::isdigit(static_cast<u8>(slice.front()))) {
            return diagnostic{"Invalid numeric literal", error::INVALID_NUMBER_LITERAL, token};
        }
        break;
    }

    // A stray byte (NUL, `#`, `$`, invalid UTF-8) must not be echoed raw into the terminal
    const auto byte{static_cast<u8>(slice.front())};
    const auto shown{std::isprint(byte) ? fmt::format("{}", static_cast<char>(byte))
                                        : fmt::format("\\x{:02X}", byte)};
    return diagnostic{
        fmt::format("Unexpected character '{}'", shown), error::UNEXPECTED_CHARACTER, token};
}

} // namespace

auto parser::reset(std::string_view input) noexcept -> void {
    ast_.reset();
    input_ = input;
    lexer_.reset(input);
    pending_docs_.clear();
    pending_module_docs_.clear();
    synthesized_stmts_.clear();
    module_doc_locked_ = false;
    doc_tokens_.clear();
    claimed_docs_.clear();
    delimiter_depth_ = 0;
    type_expression_depth_.reset();
    recovered_.clear();
    failed_arguments_.clear();
    last_defaulted_function_.reset();
    pending_impl_bound_.reset();
    comptime_param_frames_.clear();
    hidden_name_count_ = 0;
    unclosed_at_end_   = false;
    expression_errors_ = 0;
    unreadable_end_    = nullptr;
    advance(2);
}

auto parser::next_significant_token() noexcept -> token_t {
    while (true) {
        auto token{lexer_.advance()};
        switch (token.type) {
        case token_type_t::COMMENT: continue;
        case token_type_t::DOC_COMMENT:
            pending_docs_.emplace_back(token.slice, token.line);
            doc_tokens_.emplace(offset_of(token.slice), token);
            continue;
        case token_type_t::MODULE_DOC_COMMENT:
            // A `//!` past the first real token documents nothing
            if (module_doc_locked_) {
                doc_tokens_.emplace(offset_of(token.slice), token);
            } else {
                pending_module_docs_.emplace_back(token.slice, token.line);
            }
            continue;
        default: return token;
        }
    }
}

auto parser::advance(u8 times) noexcept -> const token_t& {
    for (u8 i = 0; i < times; ++i) {
        current_token_ = peek_token_;
        peek_token_    = next_significant_token();
        switch (current_token_.type) {
        case token_type_t::LPAREN:
        case token_type_t::LBRACKET:
        case token_type_t::LBRACE:   ++delimiter_depth_; break;
        case token_type_t::RPAREN:
        case token_type_t::RBRACKET:
        case token_type_t::RBRACE:
            if (delimiter_depth_ > 0) { --delimiter_depth_; }
            break;
        default: break;
        }
    }
    return current_token_;
}

auto parser::consume(ast::AST& ast, ghoti::arena& arena) -> diagnostics {
    PROFILE_FUNCTION();
    closes_by_indentation_ = false;
    auto by_braces{read_all(ast, arena)};
    if (!unclosed_at_end_) { return by_braces; }

    // A brace missing its partner is matched by indentation, where that leaves no more errors
    closes_by_indentation_ = true;
    auto by_indentation{read_all(ast, arena)};
    if (by_indentation.size() <= by_braces.size()) { return by_indentation; }
    closes_by_indentation_ = false;
    return read_all(ast, arena);
}

auto parser::read_all(ast::AST& ast, ghoti::arena& arena) -> diagnostics {
    PROFILE_FUNCTION();
    reset(input_);
    ast.clear();
    ast.set_arena(arena);
    ast_.emplace(ast);

    // A `//!` block at the very top of the file documents the module itself.
    if (!pending_module_docs_.empty()) { ast.set_module_doc(join_docs(pending_module_docs_)); }
    pending_module_docs_.clear();
    module_doc_locked_ = true;

    // Splits `pending_docs_` around a just-parsed statement: lines above it lead, a line on its
    // last line trails, lines strictly inside it are nested and dropped, the rest carry forward.
    // Lines at or above `floor_line` belong to an enclosing statement.
    const auto attach_docs = [&](this const auto& self,
                                 ast::node_id     node,
                                 usize            start_line,
                                 usize            floor_line = 0) -> void {
        // A top-level `@cfg` block's items are module-level declarations too
        if (const auto cfg{ast.get_as_opt<ast::cfg_stmt>(node)}) {
            for (const auto& arm : cfg->arms) {
                for (const auto item : arm.items) {
                    self(*item, ast.location_of(*item).line, start_line);
                }
            }
        }

        const auto                end_line{ast.end_location_of(node).line};
        std::vector<pending_doc>  leading;
        stdx::option<pending_doc> trailing;
        std::erase_if(pending_docs_, [&](const pending_doc& doc) -> bool {
            if (floor_line != 0 && doc.line <= floor_line) { return false; }
            if (doc.line < start_line) {
                leading.emplace_back(doc);
                return true;
            }
            if (doc.line == end_line) {
                trailing.emplace(doc);
                return true;
            }
            return doc.line < end_line;
        });
        if (trailing) { leading.emplace_back(*trailing); }
        if (leading.empty()) { return; }

        stdx::option<ast::identifier_handle> name;
        if (const auto decl{ast.get_as_opt<ast::decl_stmt>(node)}) {
            name.emplace(decl->name);
        } else if (const auto import_node{ast.get_as_opt<ast::import_stmt>(node)}) {
            if (import_node->alias) { name.emplace(*import_node->alias); }
        }
        if (name) {
            ast.attach_doc({ast.location_of(*name), ast.end_location_of(*name)},
                           join_docs(leading));
            claim_docs(leading);
        }
    };

    diagnostics diagnostics;

    // A file's `@cfg(...);` takes every statement after it into its one arm
    stdx::option<ast::node_id> file_gate;
    const auto                 add_root{[&](ast::node_id id) -> void {
        if (file_gate) {
            ast.get_as_mut<ast::cfg_stmt>(*file_gate).arms.front().items.emplace_back(id);
        } else {
            ast.add_root(id);
        }
    }};

    bool first{true};
    while (!current_token_is(token_type_t::END)) {
        // Advance through any amount of semicolons
        const auto skip = [](token_type_t tt) -> bool { return tt == token_type_t::SEMICOLON; };
        if (skip(current_token_.type)) { while (skip(advance().type)); } // NOLINT
        if (current_token_is(token_type_t::END)) { break; }

        const auto       stmt_start_line{current_token_.line};
        const checkpoint stmt_start{*this};
        if (std::exchange(first, false)) {
            first_statement_.emplace(current_token_.line, current_token_.column);
        }
        auto stmt{parse_statement()};
        first_statement_.reset();
        if (stmt) {
            add_root(**stmt);
            attach_docs(**stmt, stmt_start_line);
            for (const auto synthesized : take_synthesized()) { add_root(*synthesized); }
            const auto gate{ast.get_as_opt<ast::cfg_stmt>(**stmt)};
            if (!file_gate && gate && gate->whole_file) { file_gate.emplace(**stmt); }
        } else if (recovers_) {
            abandon_statement(stmt_start, std::move(stmt.error()));
        } else {
            diagnostics.emplace_back(std::move(stmt.error()));
            skip_failed_statement(stmt_start);
        }
        for (auto& recovered : recovered_) { diagnostics.emplace_back(std::move(recovered)); }
        recovered_.clear();
        advance();
    }

    // A file's gate ends where the last statement it took does
    if (file_gate) {
        auto& arm{ast.get_as_mut<ast::cfg_stmt>(*file_gate).arms.front()};
        if (!arm.items.empty()) { arm.close.emplace(ast.end_location_of(*arm.items.back())); }
    }

    pending_docs_.clear();
    // A parse error already skips text, so its docs would only add noise
    if (diagnostics.empty()) { report_misplaced_docs(diagnostics); }
    return diagnostics;
}

auto parser::report_misplaced_docs(diagnostics& diagnostics) const -> void {
    for (const auto& [offset, token] : doc_tokens_) {
        if (claimed_docs_.contains(offset)) { continue; }
        diagnostics.emplace_back(
            token.type == token_type_t::MODULE_DOC_COMMENT
                ? "A `//!` module doc comment must come before any code"
                : "A `///` doc comment must precede a declaration, member, or parameter",
            error::MISPLACED_DOC_COMMENT,
            token);
    }
}

auto parser::skip_failed_statement(const checkpoint& stmt_start) -> void {
    rollback(stmt_start);
    const auto begins_statement{[](const token_t& token) {
        return token.is_member_token() || token.type == token_type_t::TEST ||
               token.type == token_type_t::IMPL || token.type == token_type_t::END;
    }};

    usize depth{0};
    while (!current_token_is(token_type_t::END)) {
        switch (current_token_.type) {
        case token_type_t::LBRACE:
        case token_type_t::LPAREN:
        case token_type_t::LBRACKET: ++depth; break;
        case token_type_t::RPAREN:
        case token_type_t::RBRACKET:
            if (depth > 0) { --depth; }
            break;
        case token_type_t::RBRACE:
            if (depth > 0) { --depth; }
            // A brace-terminated statement (`test`, `impl`) has no trailing semicolon
            if (depth == 0 && begins_statement(peek_token_)) { return; }
            break;
        case token_type_t::SEMICOLON:
            if (depth == 0) { return; }
            break;
        default: break;
        }
        advance();
    }
}

namespace {

// Drops the innermost bracket `closer` matches, and with it any left open inside
auto close_bracket(std::vector<token_type_t>& open, token_type_t closer) -> void {
    const auto opener{closer == token_type_t::RPAREN     ? token_type_t::LPAREN
                      : closer == token_type_t::RBRACKET ? token_type_t::LBRACKET
                                                         : token_type_t::LBRACE};
    const auto found{std::ranges::find_last(open, opener)};
    open.erase(found.begin(), open.end());
}

[[nodiscard]] auto same_place(const stdx::option<source_location>& a,
                              const stdx::option<source_location>& b) -> bool {
    return a && b && a->line == b->line && a->column == b->column;
}

[[nodiscard]] constexpr auto closes_bracket(token_type_t type) noexcept -> bool {
    return type == token_type_t::RPAREN || type == token_type_t::RBRACKET ||
           type == token_type_t::RBRACE;
}

} // namespace

auto parser::note_recovered(diagnostic error) -> void {
    const bool repeated{std::ranges::any_of(recovered_, [&](const diagnostic& earlier) {
        return same_place(earlier.location(), error.location());
    })};
    if (!repeated) { recovered_.emplace_back(std::move(error)); }
}

auto parser::abandon_statement(const checkpoint& start, diagnostic error) -> void {
    const auto error_line{
        error.location().transform([](const source_location& at) { return at.line; }).value_or(0)};

    // What the statement's own blocks went on past is still wrong
    const auto              kept{std::min(start.recovered_len_, recovered_.size())};
    std::vector<diagnostic> inner{
        std::make_move_iterator(recovered_.begin() + static_cast<isize>(kept)),
        std::make_move_iterator(recovered_.end())};
    // An unreadable expression on the same line is the mistake, and what failed after it follows
    const bool explained{expression_errors_ > start.expression_errors_ &&
                         expression_error_line_ == error_line};
    rollback(start);
    recovered_.append_range(std::move(inner));
    if (!explained) { note_recovered(std::move(error)); }
    pending_impl_bound_.reset();
    infer_next_fn_params_     = false;
    signature_defaults_armed_ = false;

    const auto                first{current_token_};
    std::vector<token_type_t> open;
    while (!current_token_is(token_type_t::END)) {
        switch (current_token_.type) {
        case token_type_t::LPAREN:
        case token_type_t::LBRACKET:
        case token_type_t::LBRACE:    open.emplace_back(current_token_.type); break;
        case token_type_t::RPAREN:
        case token_type_t::RBRACKET:
        case token_type_t::RBRACE:    close_bracket(open, current_token_.type); break;
        case token_type_t::SEMICOLON: {
            // Nothing in `( )` or `[ ]` holds a `;`, so one there ends whatever was left open
            const auto block{std::ranges::find_last(open, token_type_t::LBRACE)};
            if (block.empty()) { return; }
            open.erase(block.begin() + 1, open.end());
            break;
        }
        default: break;
        }

        if (peek_token_is(token_type_t::END)) { return; }
        // A brace the statement never opened closes the block around it
        if (peek_token_is(token_type_t::RBRACE) &&
            !std::ranges::contains(open, token_type_t::LBRACE)) {
            return;
        }
        // From the error on, a line indented no deeper than the statement starts the next one
        const bool starts_line{peek_token_.line > current_token_.line};
        if (starts_line && peek_token_.line >= error_line &&
            (peek_token_.column < first.column ||
             (peek_token_.column == first.column && !closes_bracket(peek_token_.type)))) {
            return;
        }
        advance();
    }
}

auto parser::expression_ends() const noexcept -> bool {
    switch (peek_token_.type) {
    case token_type_t::SEMICOLON:
    case token_type_t::COMMA:
    case token_type_t::RPAREN:
    case token_type_t::RBRACKET:
    case token_type_t::RBRACE:
    case token_type_t::END:       return true;
    default:                      return peek_token_.line > current_token_.line;
    }
}

auto parser::unreadable(diagnostic error, stdx::option<ast::expr_handle> partial)
    -> ast::expr_handle {
    expression_error_line_ =
        error.location().transform([](const source_location& at) { return at.line; }).value_or(0);
    note_recovered(std::move(error));
    ++expression_errors_;
    unreadable_end_ = current_token_.slice.data();
    if (!partial) { return add_expr<ast::error_expr>(current_token_); }
    return add_expr<ast::error_expr>(get_location_of(**partial), current_token_, partial);
}

auto parser::abandoned_statement(const checkpoint& start, diagnostic error) -> ast::stmt_handle {
    abandon_statement(start, std::move(error));
    const auto first{start.current_};
    return add_stmt<ast::expr_stmt>(first, add_expr<ast::error_expr>(first), true);
}

auto parser::attach_member_doc(ast::identifier_handle name, usize floor_line, usize end_line)
    -> void {
    if (!ast_ || pending_docs_.empty()) { return; }
    const auto name_line{ast_->location_of(name).line};

    // Leading `///` lines sit between the aggregate's opening keyword (`floor_line`) and the
    // member; a trailing `///` sits on the member's own line (`X = 1, /// note`). A member
    // whose value spans lines can also trail one on its last line
    std::vector<pending_doc> owned;
    std::erase_if(pending_docs_, [&](const pending_doc& doc) -> bool {
        if ((doc.line > floor_line && doc.line < name_line) || doc.line == name_line ||
            (end_line != 0 && doc.line == end_line)) {
            owned.emplace_back(doc);
            return true;
        }
        return false;
    });
    if (owned.empty()) { return; }

    ast_->attach_doc({ast_->location_of(name), ast_->end_location_of(name)}, join_docs(owned));
    claim_docs(owned);
}

auto parser::enter_nesting() -> stdx::result<depth_guard, diagnostic> {
    depth_guard guard{nesting_depth_};
    if (nesting_depth_ > MAX_NESTING_DEPTH) {
        return make_syntax_err(
            "Code nested too deeply", error::EXPRESSION_NESTED_TOO_DEEPLY, current_token_);
    }
    return guard;
}

auto parser::expect_peek(token_type_t expected) -> stdx::result<void, diagnostic> {
    if (peek_token_is(expected)) {
        advance();
        return {};
    }
    if (inserts(expected)) {
        if (expected == token_type_t::RBRACE) { unclosed_at_end_ = true; }
        // A statement cut short by an unreadable expression has said why its `;` is missing
        const bool explained{expected == token_type_t::SEMICOLON &&
                             unreadable_end_ == current_token_.slice.data()};
        if (!explained) { note_recovered(peek_error(expected)); }
        return {};
    }
    return stdx::err{peek_error(expected)};
}

auto parser::ends_arguments() -> bool {
    // An argument that ends its line with no `,` is the last one written of a call left open
    if (!recovers_ || speculation_depth_ > 0 || peek_token_.line <= current_token_.line ||
        peek_token_is(token_type_t::COMMA) || peek_token_is(token_type_t::RPAREN)) {
        return false;
    }
    note_recovered(peek_error(token_type_t::RPAREN));
    mark_cut_short();
    return true;
}

auto parser::inserts(token_type_t expected) const noexcept -> bool {
    // A speculative parse fails so that another reading is tried
    if (!recovers_ || speculation_depth_ > 0) { return false; }
    const bool at_end{peek_token_is(token_type_t::END)};
    switch (expected) {
    case token_type_t::SEMICOLON:
        return at_end || peek_token_is(token_type_t::RBRACE) ||
               peek_token_.line > current_token_.line;
    case token_type_t::RPAREN:
    case token_type_t::RBRACKET: return at_end || peek_token_is(token_type_t::SEMICOLON);
    case token_type_t::RBRACE:   return at_end;
    default:                     return false;
    }
}

auto parser::ends_unclosed(const token_t& opener) -> bool {
    if (!closes_by_indentation_ || speculation_depth_ > 0 || peek_token_is(token_type_t::END) ||
        peek_token_.line <= current_token_.line) {
        return false;
    }
    // How far the line holding `opener` is indented
    const auto before{stdx::string::substr(input_, 0, offset_of(opener.slice))};
    const auto line_start{before.find_last_of('\n') + 1};
    const auto indent{before.find_first_not_of(" \t", line_start)};
    const auto opener_indent{(indent == std::string_view::npos ? before.size() : indent) -
                             line_start};

    // The body's own `}` sits where its opener's line starts
    const bool outside{peek_token_is(token_type_t::RBRACE) ? peek_token_.column < opener_indent
                                                           : peek_token_.column <= opener_indent};
    if (outside) { note_recovered(peek_error(token_type_t::RBRACE)); }
    return outside;
}

auto parser::at_body_end(const token_t& opener) -> bool {
    return peek_token_is(token_type_t::RBRACE) || peek_token_is(token_type_t::END) ||
           ends_unclosed(opener);
}

auto parser::expect_body_end(const token_t& opener) -> stdx::result<void, diagnostic> {
    if (ends_unclosed(opener)) { return {}; }
    return expect_peek(token_type_t::RBRACE);
}

auto parser::expect_semicolon() -> stdx::result<void, diagnostic> {
    using token_type_t::SEMICOLON;
    if (current_token_is(SEMICOLON)) { return {}; }
    return expect_peek(SEMICOLON);
}

auto parser::peek_error(token_type_t expected) -> diagnostic {
    if (auto lexer_failure{describe_illegal_token(peek_token_)}) { return *lexer_failure; }
    diagnostic error{fmt::format("Expected {}, found {}",
                                 token_type::describe(expected),
                                 token_type::describe(peek_token_.type)),
                     error::UNEXPECTED_TOKEN,
                     peek_token_};

    // A missing closer or separator goes right after the token before it
    const auto spelling{[&]() -> std::string_view {
        switch (expected) {
        case token_type_t::SEMICOLON: return ";";
        case token_type_t::RBRACE:    return "}";
        case token_type_t::RPAREN:    return ")";
        case token_type_t::RBRACKET:  return "]";
        case token_type_t::COLON:     return ":";
        case token_type_t::COMMA:     return ",";
        default:                      return {};
        }
    }()};
    if (!spelling.empty() && current_token_.type != token_type_t::END) {
        const source_location after{current_token_.line,
                                    current_token_.column + current_token_.slice.size()};
        error.with_fix(fmt::format("Insert missing '{}'", spelling),
                       {{.span = source_span::point(after), .replacement = std::string{spelling}}},
                       fix_applicability::MACHINE);
    }
    return error;
}

auto parser::get_current_precedence() const noexcept
    -> std::pair<bind_precedence, stdx::option<binding>> {
    return binding::try_get_from(current_token_.type)
        .transform(
            [](const auto& b) -> auto { return std::pair{b.precedence, stdx::option<binding>{b}}; })
        .value_or(std::pair{bind_precedence::LOWEST, stdx::none});
}

auto parser::plus_plus_ends_expression() -> bool {
    if (!peek_token_is(token_type_t::PLUS_PLUS)) { return false; }
    const transaction tx{*this};
    advance(); // current == ++
    return !get_prefix_fn_opt(peek_token_.type);
}

auto parser::peek_is_with() -> bool {
    if (!peek_token_is(token_type_t::IDENT) || peek_token_.slice != "with" || in_pattern_) {
        return false;
    }
    const transaction tx{*this};
    advance(); // current == with
    if (!peek_token_is(token_type_t::DOT)) { return false; }
    advance();
    return peek_token_is(token_type_t::LBRACE);
}

auto parser::peek_binding_precedence() -> bind_precedence {
    if (plus_plus_ends_expression()) { return bind_precedence::GROUP_CALL_IDX; }
    // `base with .{ ... }` binds as tightly as a call
    if (peek_is_with()) { return bind_precedence::GROUP_CALL_IDX; }
    return get_peek_precedence().first;
}

auto parser::get_peek_precedence() const noexcept
    -> std::pair<bind_precedence, stdx::option<binding>> {
    return binding::try_get_from(peek_token_.type)
        .transform(
            [](const auto& b) -> auto { return std::pair{b.precedence, stdx::option<binding>{b}}; })
        .value_or(std::pair{bind_precedence::LOWEST, stdx::none});
}

// `extern struct`, `extern union`, and `extern fn` start a type, not an `extern` declaration
auto parser::starts_extern_type() const noexcept -> bool {
    if (!current_token_is(token_type_t::EXTERN)) { return false; }
    switch (peek_token_.type) {
    case token_type_t::STRUCT:
    case token_type_t::UNION:
    case token_type_t::PACKED:
    case token_type_t::FUNCTION: return true;
    default:                     return false;
    }
}

auto parser::next_hidden_name() -> std::string_view {
    return ast_->intern(fmt::format("__ghoti_destructure@{}", hidden_name_count_++));
}

auto parser::parse_statement(semicolon_behavior behavior)
    -> stdx::result<ast::stmt_handle, diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto nesting{TRY(enter_nesting())};
    // Not all decls are public so the condition needs to be rechecked
    if (current_token_is(token_type_t::PUBLIC)) {
        switch (peek_token_.type) {
        case token_type_t::IMPORT: return ast::import_stmt::parse(*this);
        default:                   return ast::decl_stmt::parse(*this);
        }
    } else if (current_token_is(token_type_t::COMPTIME)) {
        if (peek_token_is(token_type_t::LBRACE)) { return ast::block_stmt::parse(*this, true); }
        if (peek_token_is(token_type_t::LET)) { return ast::decl_stmt::parse(*this); }
        // `comptime x = ...` / `comptime x: T` is a declaration missing its `let mut`; an
        // assignment can't be forced to compile time anyway
        const bool missing_let{[&] {
            if (!peek_token_is(token_type_t::IDENT)) { return false; }
            const transaction tx{*this};
            advance();
            if (peek_token_is(token_type_t::ASSIGN)) { return true; }
            if (!peek_token_is(token_type_t::COLON)) { return false; }
            advance();
            return !peek_token_is(token_type_t::LBRACE);
        }()};
        if (missing_let) { return ast::decl_stmt::parse(*this); }
        return ast::expr_stmt::parse(*this, behavior);
    } else if (current_token_.is_decl_token() && !starts_extern_type()) {
        return ast::decl_stmt::parse(*this);
    }

    switch (current_token_.type) {
    case token_type_t::BUILTIN_CFG: return ast::cfg_stmt::parse(*this);
    case token_type_t::LBRACE:      return ast::block_stmt::parse(*this);
    case token_type_t::BREAK:       return ast::break_stmt::parse(*this, behavior);
    case token_type_t::CONTINUE:    return ast::continue_stmt::parse(*this, behavior);
    case token_type_t::DEFER:       return ast::defer_stmt::parse(*this);
    case token_type_t::ERRDEFER:    return ast::errdefer_stmt::parse(*this);
    case token_type_t::UNDERSCORE:  return ast::discard_stmt::parse(*this);
    case token_type_t::IMPL:        return ast::impl_stmt::parse(*this);
    case token_type_t::IMPORT:      return ast::import_stmt::parse(*this);
    case token_type_t::RETURN:      return ast::return_stmt::parse(*this, behavior);
    case token_type_t::YIELD:       return ast::yield_stmt::parse(*this, behavior);
    case token_type_t::TEST:        return ast::test_stmt::parse(*this);
    default:                        return ast::expr_stmt::parse(*this, behavior);
    }
}

auto parser::parse_expression(bind_precedence precedence)
    -> stdx::result<ast::expr_handle, diagnostic> {
    PROFILE_FINE_FUNCTION();
    if (current_token_is(token_type_t::END)) {
        return make_syntax_err("Expected an expression, found the end of input",
                               error::END_OF_TOKEN_STREAM,
                               current_token_);
    }

    const auto nesting{TRY(enter_nesting())};

    const bool opens_capture{in_pattern_ && (current_token_is(token_type_t::BW_OR) ||
                                             current_token_is(token_type_t::UNDERSCORE))};
    const auto prefix{opens_capture ? stdx::option<prefix_fn>{ast::capture_pattern_expr::parse}
                                    : get_prefix_fn_opt(current_token_.type)};
    if (!prefix) {
        if (auto lexer_failure{describe_illegal_token(current_token_)}) {
            return stdx::err{std::move(*lexer_failure)};
        }
        if (current_token_is(token_type_t::SLASH) && peek_token_is(token_type_t::STAR)) {
            return make_syntax_err("Block comments are not supported; use `//` line comments",
                                   error::MISSING_PREFIX_PARSER,
                                   current_token_);
        }
        return make_syntax_err(fmt::format("Expected an expression, found {}",
                                           token_type::describe(current_token_.type)),
                               error::MISSING_PREFIX_PARSER,
                               current_token_);
    }
    auto lhs_expression{TRY((*prefix)(*this))};

    // Each chained operator deepens the (left-leaning) tree the later passes recurse through
    usize chain_length{0};
    // A branch that ended on its own `;`, as `if (c) 1 else 2;` does, ends the expression too
    while (!current_token_is(token_type_t::SEMICOLON) && !peek_token_is(token_type_t::SEMICOLON) &&
           precedence < peek_binding_precedence()) {
        // In a pattern, `|` opens a capture and `:` a destructuring's type
        const bool ends_pattern{in_pattern_ && (peek_token_is(token_type_t::BW_OR) ||
                                                peek_token_is(token_type_t::COLON))};
        if (ends_type_expression() || ends_pattern ||
            (colon_ends_ && peek_token_is(token_type_t::COLON))) {
            break;
        }
        const auto infix{peek_is_with() ? stdx::option<infix_fn>{ast::with_expr::parse}
                                        : get_poll_infix_fn_opt(peek_token_.type)};
        if (!infix) { break; }
        if (++chain_length > MAX_OPERATOR_CHAIN) {
            return make_syntax_err(
                "Expression chains too many operators; split it into intermediate values",
                error::EXPRESSION_NESTED_TOO_DEEPLY,
                peek_token_);
        }
        const bool member{peek_token_is(token_type_t::DOT)};
        advance();
        auto extended{(*infix)(*this, lhs_expression)};
        if (!extended) {
            const auto at{extended.error().location()};
            const bool ahead{at &&
                             (at->line > peek_token_.line ||
                              (at->line == peek_token_.line && at->column >= peek_token_.column))};
            const bool at_end{at && current_token_is(token_type_t::SEMICOLON) &&
                              at->line == current_token_.line &&
                              at->column == current_token_.column};
            if (recovers_ && (member || speculation_depth_ == 0) &&
                (at_end || (ahead && expression_ends()))) {
                return unreadable(std::move(extended.error()), lhs_expression);
            }
            return stdx::err{std::move(extended.error())};
        }
        lhs_expression = *extended;
    }

    if (in_pattern_ && precedence == bind_precedence::LOWEST &&
        peek_token_is(token_type_t::BW_OR)) {
        return ast::bound_pattern_expr::parse(*this, lhs_expression);
    }
    return lhs_expression;
}

[[nodiscard]] auto parser::parse_restricted_statement(error error, semicolon_behavior behavior)
    -> stdx::result<ast::stmt_handle, diagnostic> {
    auto clause{TRY(parse_statement(behavior))};

    // The clause can only be a jump, block, or expression statement
    if (!clause.any<ast::expr_stmt,
                    ast::break_stmt,
                    ast::continue_stmt,
                    ast::return_stmt,
                    ast::yield_stmt,
                    ast::block_stmt>()) {
        return make_syntax_err(error, get_span_of(*clause));
    }
    return clause;
}

[[nodiscard]] auto parser::try_parse_restricted_alternate(error error, semicolon_behavior behavior)
    -> stdx::result<stdx::option<ast::stmt_handle>, diagnostic> {
    if (peek_token_is(token_type_t::ELSE)) {
        // Advance twice to actually look at the statement's first token
        advance(2);
        return TRY(parse_restricted_statement(error, behavior));
    }
    return stdx::none;
}

[[nodiscard]] auto parser::parse_cfg_predicate() -> stdx::result<ast::expr_handle, diagnostic> {
    TRY(expect_peek(token_type_t::LPAREN));
    advance();
    if (current_token_is(token_type_t::RPAREN)) {
        return make_syntax_err(
            "@cfg requires a predicate", error::CFG_MISSING_PREDICATE, get_current_token());
    }
    const auto predicate{TRY(parse_expression())};
    TRY(expect_peek(token_type_t::RPAREN));
    return predicate;
}

namespace {

constexpr auto PREFIX_FNS = [] -> auto {
    stdx::fixed::enum_map<token_type_t, parser::prefix_fn> fns;

    fns[token_type_t::IDENT]            = ast::parse_identifier_reference;
    fns[token_type_t::CHAR]             = ast::int_literal_expr::parse;
    fns[token_type_t::REAL]             = ast::float_literal_expr::parse;
    fns[token_type_t::BANG]             = ast::unary_expr::parse;
    fns[token_type_t::NOT]              = ast::unary_expr::parse;
    fns[token_type_t::MINUS]            = ast::unary_expr::parse;
    fns[token_type_t::MINUS_PERCENT]    = ast::unary_expr::parse;
    fns[token_type_t::PLUS]             = ast::unary_expr::parse;
    fns[token_type_t::STAR]             = ast::dereference_expr::parse;
    fns[token_type_t::BW_AND]           = ast::reference_expr::parse;
    fns[token_type_t::AND_MUT]          = ast::reference_expr::parse;
    fns[token_type_t::CARET]            = ast::address_of_expr::parse;
    fns[token_type_t::CARET_MUT]        = ast::address_of_expr::parse;
    fns[token_type_t::AND_MUT_POLY]     = ast::reference_expr::parse;
    fns[token_type_t::CARET_MUT_POLY]   = ast::address_of_expr::parse;
    fns[token_type_t::DOT]              = ast::implicit_access_expr::parse;
    fns[token_type_t::DOT_DOT]          = ast::range_expr::parse; // `..hi` / `..` in `[]`
    fns[token_type_t::DOT_DOT_EQ]       = ast::range_expr::parse; // `..=hi` in `[]`
    fns[token_type_t::BOOLEAN_TRUE]     = ast::bool_expr::parse;
    fns[token_type_t::BOOLEAN_FALSE]    = ast::bool_expr::parse;
    fns[token_type_t::UNDEFINED]        = ast::undefined_expr::parse;
    fns[token_type_t::NULLPTR]          = ast::nullptr_expr::parse;
    fns[token_type_t::UNREACHABLE]      = ast::unreachable_expr::parse;
    fns[token_type_t::LBRACE]           = ast::void_expr::parse;
    fns[token_type_t::STRING]           = ast::string_expr::parse;
    fns[token_type_t::MULTILINE_STRING] = ast::string_expr::parse;
    fns[token_type_t::LPAREN]           = ast::grouped_expr::parse;
    fns[token_type_t::IF]               = ast::if_expr::parse;
    fns[token_type_t::FUNCTION]         = ast::function_expr::parse;
    fns[token_type_t::AT_LBRACKET]      = ast::parse_attributed_function_expr;
    fns[token_type_t::STRUCT]           = ast::struct_expr::parse;
    fns[token_type_t::UNION]            = ast::union_expr::parse;
    fns[token_type_t::INTERFACE]        = ast::interface_expr::parse;
    fns[token_type_t::DYN]              = ast::type_expr::parse_dyn;
    fns[token_type_t::EXTERN]           = ast::parse_modified_struct_or_union;
    fns[token_type_t::PACKED]           = ast::parse_modified_struct_or_union;
    fns[token_type_t::ENUM]             = ast::enum_expr::parse;
    fns[token_type_t::MATCH]            = ast::match_expr::parse;
    fns[token_type_t::ASM]              = ast::asm_expr::parse;
    fns[token_type_t::LBRACKET]         = ast::array_expr::parse;
    fns[token_type_t::FOR]              = ast::for_loop_expr::parse;
    fns[token_type_t::WHILE]            = ast::while_loop_expr::parse;
    fns[token_type_t::DO]               = ast::do_while_loop_expr::parse;
    fns[token_type_t::LOOP]             = ast::infinite_loop_expr::parse;
    fns[token_type_t::UNROLL]           = ast::parse_unrolled_loop;
    fns[token_type_t::PLUS_PLUS]        = ast::step_expr::parse;
    fns[token_type_t::MINUS_MINUS]      = ast::step_expr::parse;

    for (const auto tt : stdx::enum_range<token_type_t::INT_2, token_type_t::INT_16>()) {
        fns[tt] = ast::int_literal_expr::parse;
    }

    for (const auto tt : ALL_PRIMITIVES) { fns[tt] = ast::identifier_expr::parse; }
    // Type keywords with no primitive spelling still name a type value (`const H = ^mut opaque;`)
    for (const auto tt :
         {token_type_t::TYPE_TYPE, token_type_t::AUTO_TYPE, token_type_t::NORETURN}) {
        fns[tt] = ast::identifier_expr::parse;
    }
    fns[token_type_t::OPAQUE_TYPE]       = ast::parse_opaque;
    fns[token_type_t::BUILTIN]           = ast::identifier_expr::parse;
    fns[token_type_t::BUILTIN_CFG_VALUE] = ast::cfg_value_expr::parse;
    fns[token_type_t::COMPTIME]          = ast::parse_comptime_expr;

    return fns;
}();

constexpr auto INFIX_FNS = [] -> auto {
    stdx::fixed::enum_map<token_type_t, parser::infix_fn> fns;

    fns[token_type_t::PLUS]                 = ast::binary_expr::parse;
    fns[token_type_t::PLUS_PLUS]            = ast::step_expr::parse_plus_plus;
    fns[token_type_t::MINUS_MINUS]          = ast::step_expr::parse_postfix;
    fns[token_type_t::PIPE_PIPE]            = ast::binary_expr::parse;
    fns[token_type_t::PLUS_PERCENT]         = ast::binary_expr::parse;
    fns[token_type_t::PLUS_PIPE]            = ast::binary_expr::parse;
    fns[token_type_t::MINUS]                = ast::binary_expr::parse;
    fns[token_type_t::MINUS_PERCENT]        = ast::binary_expr::parse;
    fns[token_type_t::MINUS_PIPE]           = ast::binary_expr::parse;
    fns[token_type_t::STAR]                 = ast::binary_expr::parse;
    fns[token_type_t::STAR_PERCENT]         = ast::binary_expr::parse;
    fns[token_type_t::STAR_PIPE]            = ast::binary_expr::parse;
    fns[token_type_t::SLASH]                = ast::binary_expr::parse;
    fns[token_type_t::PERCENT]              = ast::binary_expr::parse;
    fns[token_type_t::LT]                   = ast::binary_expr::parse;
    fns[token_type_t::LT_EQ]                = ast::binary_expr::parse;
    fns[token_type_t::GT]                   = ast::binary_expr::parse;
    fns[token_type_t::GT_EQ]                = ast::binary_expr::parse;
    fns[token_type_t::EQ]                   = ast::binary_expr::parse;
    fns[token_type_t::NEQ]                  = ast::binary_expr::parse;
    fns[token_type_t::BOOLEAN_AND]          = ast::binary_expr::parse;
    fns[token_type_t::BOOLEAN_OR]           = ast::binary_expr::parse;
    fns[token_type_t::BW_AND]               = ast::binary_expr::parse;
    fns[token_type_t::BW_OR]                = ast::binary_expr::parse;
    fns[token_type_t::CARET]                = ast::binary_expr::parse;
    fns[token_type_t::SHR]                  = ast::binary_expr::parse;
    fns[token_type_t::SHL]                  = ast::binary_expr::parse;
    fns[token_type_t::SHL_PERCENT]          = ast::binary_expr::parse;
    fns[token_type_t::SHL_PIPE]             = ast::binary_expr::parse;
    fns[token_type_t::DOT]                  = ast::parse_member_or_await;
    fns[token_type_t::DOT_DOT]              = ast::range_expr::parse;
    fns[token_type_t::DOT_DOT_EQ]           = ast::range_expr::parse;
    fns[token_type_t::LPAREN]               = ast::call_expr::parse;
    fns[token_type_t::LBRACKET]             = ast::index_expr::parse;
    fns[token_type_t::QUESTION]             = ast::unwrap_expr::parse;
    fns[token_type_t::BANG]                 = ast::unwrap_expr::parse;
    fns[token_type_t::LBRACE]               = ast::initializer_expr::parse;
    fns[token_type_t::ASSIGN]               = ast::assignment_expr::parse;
    fns[token_type_t::PLUS_ASSIGN]          = ast::assignment_expr::parse;
    fns[token_type_t::PLUS_PERCENT_ASSIGN]  = ast::assignment_expr::parse;
    fns[token_type_t::PLUS_PIPE_ASSIGN]     = ast::assignment_expr::parse;
    fns[token_type_t::MINUS_ASSIGN]         = ast::assignment_expr::parse;
    fns[token_type_t::MINUS_PERCENT_ASSIGN] = ast::assignment_expr::parse;
    fns[token_type_t::MINUS_PIPE_ASSIGN]    = ast::assignment_expr::parse;
    fns[token_type_t::STAR_ASSIGN]          = ast::assignment_expr::parse;
    fns[token_type_t::STAR_PERCENT_ASSIGN]  = ast::assignment_expr::parse;
    fns[token_type_t::STAR_PIPE_ASSIGN]     = ast::assignment_expr::parse;
    fns[token_type_t::SLASH_ASSIGN]         = ast::assignment_expr::parse;
    fns[token_type_t::PERCENT_ASSIGN]       = ast::assignment_expr::parse;
    fns[token_type_t::BW_AND_ASSIGN]        = ast::assignment_expr::parse;
    fns[token_type_t::BW_OR_ASSIGN]         = ast::assignment_expr::parse;
    fns[token_type_t::SHL_ASSIGN]           = ast::assignment_expr::parse;
    fns[token_type_t::SHL_PERCENT_ASSIGN]   = ast::assignment_expr::parse;
    fns[token_type_t::SHL_PIPE_ASSIGN]      = ast::assignment_expr::parse;
    fns[token_type_t::SHR_ASSIGN]           = ast::assignment_expr::parse;
    fns[token_type_t::NOT_ASSIGN]           = ast::assignment_expr::parse;
    fns[token_type_t::XOR_ASSIGN]           = ast::assignment_expr::parse;
    fns[token_type_t::COLON]                = ast::label_expr::parse;

    return fns;
}();

} // namespace

auto parser::get_prefix_fn_opt(token_type_t tt) noexcept -> stdx::option<prefix_fn> {
    return PREFIX_FNS.get_opt(tt);
}

auto parser::ends_type_expression() const noexcept -> bool {
    if (!type_expression_depth_ || *type_expression_depth_ != delimiter_depth_) { return false; }
    if (peek_token_.type == token_type_t::LBRACE) { return true; }
    const auto peek_binding{binding::try_get_from(peek_token_.type)};
    return peek_binding && peek_binding->precedence == bind_precedence::ASSIGNMENT;
}

auto parser::get_poll_infix_fn_opt(token_type_t tt) noexcept -> stdx::option<infix_fn> {
    return INFIX_FNS.get_opt(tt);
}

auto parser::get_location_of(ast::node_id id) -> source_location { return ast_->location_of(id); }

auto parser::get_location_of(ast::explicit_type_id id) -> source_location {
    return ast_->location_of(id);
}

auto parser::get_span_of(ast::node_id id) -> source_span {
    return {ast_->location_of(id), ast_->end_location_of(id)};
}

auto parser::get_span_of(ast::explicit_type_id id) -> source_span {
    return {ast_->location_of(id), ast_->end_location_of(id)};
}

} // namespace ghoti::syntax
