#include "compiler/module/fingerprint.hh"

#include <algorithm>
#include <iterator>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/text_shift.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "support/source_file.hh"
#include "support/string_utils.hh"

namespace ghoti::mod {

namespace {

using syntax::token_type_t;

// A stretch of the source, by byte offset
struct stretch {
    usize start{0};
    usize end{0};
    // The declaration or test a body is written under
    stdx::option<ast::node_id> owner{};

    [[nodiscard]] auto holds(const stretch& other) const noexcept -> bool {
        return start <= other.start && other.end <= end;
    }
    [[nodiscard]] auto holds(const lexed_token& token) const noexcept -> bool {
        return start <= token.start && token.end <= end;
    }
};

[[nodiscard]] auto is_comment(token_type_t type) noexcept -> bool {
    return type == token_type_t::COMMENT || type == token_type_t::DOC_COMMENT ||
           type == token_type_t::MODULE_DOC_COMMENT;
}

// A token that makes a signature depend on its caller or on the function's own body
[[nodiscard]] auto is_generic_marker(token_type_t type) noexcept -> bool {
    using enum token_type_t;
    return type == AUTO_TYPE || type == TYPE_TYPE || type == COMPTIME || type == IMPL ||
           type == WHERE || type == ELLIPSIS || type == BUILTIN;
}

// One module's tokens with what the AST says about the functions among them
class module_tokens {
  public:
    module_tokens(const source_file& source, const ast::AST& ast, const comptime_read_set& read)
        : source_{source}, ast_{ast}, read_{read}, text_{std::string_view{source}},
          lexed_{lex_tokens(text_)}, tokens_{lexed_} {}

    // Over tokens lexed before, which must outlive this
    module_tokens(const source_file&           source,
                  const ast::AST&              ast,
                  const comptime_read_set&     read,
                  gsl::span<const lexed_token> tokens)
        : source_{source}, ast_{ast}, read_{read}, text_{std::string_view{source}},
          tokens_{tokens} {}

    [[nodiscard]] auto interface() const -> u64 {
        const auto           elided{elided_bodies()};
        string_utils::digest hash;
        auto                 next{elided.begin()};
        for (const auto& token : tokens_) {
            while (next != elided.end() && next->end <= token.start) { ++next; }
            if (next != elided.end() && next->holds(token)) {
                // One marker per body, at its opening brace
                if (token.start == next->start) { hash.add(ELIDED); }
                continue;
            }
            add(hash, token);
        }
        return hash.value();
    }

    [[nodiscard]] auto impls() const -> u64 {
        string_utils::digest hash;
        for (const auto id : ast_.nodes_of<ast::impl_stmt>()) {
            for (const auto& token : tokens_in(span_of(id))) {
                if (token.type == token_type_t::LBRACE) { break; }
                add(hash, token);
            }
            hash.add(SEPARATOR);
        }
        add_derives(hash);
        return hash.value();
    }

    // The bodies left out of the interface hash, sorted and apart from one another
    [[nodiscard]] auto elided_bodies() const -> std::vector<stretch> {
        std::vector<stretch> kept_whole;
        std::vector<stretch> bodies;
        for (const auto id : ast_.nodes_of<ast::interface_expr>()) {
            kept_whole.emplace_back(span_of(id));
        }
        // A generic impl's methods are instantiated by whoever the impl applies to
        for (const auto id : ast_.nodes_of<ast::impl_stmt>()) {
            const auto& impl{ast_.get_as<ast::impl_stmt>(id)};
            if (!impl.impl_params.empty() || !impl.where_clause.empty()) {
                kept_whole.emplace_back(span_of(id));
            }
        }
        for (const auto id : ast_.nodes_of<ast::function_expr>()) {
            const auto& fn{ast_.get_as<ast::function_expr>(id)};
            if (!fn.body) { continue; }
            const auto name{name_of(fn)};
            if (!name || read_.contains(*name) || !is_plain(id, fn)) {
                kept_whole.emplace_back(span_of(id));
                continue;
            }
            auto body{span_of(*fn.body)};
            body.owner.emplace(*fn.declaring_decl);
            bodies.emplace_back(body);
        }
        for (const auto id : ast_.nodes_of<ast::test_stmt>()) {
            auto body{span_of(ast_.get_as<ast::test_stmt>(id).block)};
            body.owner.emplace(id);
            bodies.emplace_back(body);
        }

        std::erase_if(bodies, [&](const stretch& body) {
            return std::ranges::any_of(kept_whole,
                                       [&](const stretch& whole) { return whole.holds(body); });
        });
        std::ranges::sort(bodies, {}, &stretch::start);

        // A body inside another elided one goes with it
        std::vector<stretch> apart;
        for (const auto& body : bodies) {
            if (apart.empty() || !apart.back().holds(body)) { apart.emplace_back(body); }
        }
        return apart;
    }

    [[nodiscard]] auto tokens() const noexcept -> gsl::span<const lexed_token> { return tokens_; }
    [[nodiscard]] auto text_of(const lexed_token& token) const -> std::string_view {
        return stdx::string::substr(text_, token.start, token.end - token.start);
    }

  private:
    static constexpr std::string_view ELIDED{"\x01"};
    static constexpr std::string_view SEPARATOR{"\x02"};

  private:
    template <typename ID> [[nodiscard]] auto span_of(ID id) const -> stretch {
        return {.start = source_.offset_of(ast_.location_of(id)),
                .end   = source_.offset_of(ast_.end_location_of(id))};
    }

    [[nodiscard]] auto tokens_in(stretch within) const -> gsl::span<const lexed_token> {
        const auto first{std::ranges::lower_bound(
            tokens_, within.start, {}, [](const auto& t) { return t.start; })};
        const auto last{std::ranges::lower_bound(
            tokens_, within.end, {}, [](const auto& t) { return t.start; })};
        const auto from{static_cast<usize>(first - tokens_.begin())};
        return tokens_.subspan(from, static_cast<usize>(last - first));
    }

    auto add(string_utils::digest& hash, const lexed_token& token) const -> void {
        hash.add(stdx::string::substr(text_, token.start, token.end - token.start)).add(SEPARATOR);
    }

    // Every `@[...]` naming `derive`, with the declaration it is written on up to its `=`
    auto add_derives(string_utils::digest& hash) const -> void {
        for (usize i{0}; i < tokens_.size(); ++i) {
            if (tokens_[i].type != token_type_t::AT_LBRACKET) { continue; }
            auto close{i};
            while (close < tokens_.size() && tokens_[close].type != token_type_t::RBRACKET) {
                ++close;
            }
            const auto derives{std::ranges::any_of(
                tokens_.begin() + static_cast<idiff>(i),
                tokens_.begin() + static_cast<idiff>(std::min(close, tokens_.size())),
                [&](const lexed_token& t) { return text_of(t) == "derive"; })};
            if (!derives) { continue; }

            for (auto at{i}; at < tokens_.size() && text_of(tokens_[at]) != "="; ++at) {
                add(hash, tokens_[at]);
            }
            hash.add(SEPARATOR);
        }
    }

    [[nodiscard]] auto name_of(const ast::function_expr& fn) const
        -> stdx::option<std::string_view> {
        if (!fn.declaring_decl) { return stdx::none; }
        const auto decl{ast_.get_as_opt<ast::decl_stmt>(*fn.declaring_decl)};
        const auto name{decl ? ast_.get_as_opt<ast::identifier_expr>(decl->name) : stdx::none};
        if (!name) { return stdx::none; }
        return name->name;
    }

    // Whether callers see only the signature: nothing in it is inferred or bound per call
    [[nodiscard]] auto is_plain(ast::node_id id, const ast::function_expr& fn) const -> bool {
        const auto bound_per_call{std::ranges::any_of(fn.parameters, [](const auto& param) {
            return param.is_comptime || param.is_pack || !param.explicit_type;
        })};
        if (bound_per_call || fn.is_type_expr || !fn.impl_bounds.empty() ||
            !fn.where_clause.empty() || !fn.captures.empty()) {
            return false;
        }
        const stretch signature{.start = span_of(id).start, .end = span_of(*fn.body).start};
        return std::ranges::none_of(tokens_in(signature),
                                    [](const auto& t) { return is_generic_marker(t.type); });
    }

  private:
    const source_file&       source_;
    const ast::AST&          ast_;
    const comptime_read_set& read_;
    std::string_view         text_;
    // Its own tokens, when none were handed in
    lexed_tokens                 lexed_;
    gsl::span<const lexed_token> tokens_;
};

} // namespace

auto elided_bodies(const source_file& source, const ast::AST& ast, const comptime_read_set& read)
    -> std::vector<elided_body> {
    PROFILE_FUNCTION();
    std::vector<elided_body> bodies;
    for (const auto& body : module_tokens{source, ast, read}.elided_bodies()) {
        bodies.emplace_back<elided_body>(
            {.owner = *body.owner, .start = body.start, .end = body.end});
    }
    return bodies;
}

namespace {

// The bytes the lexer read for a token, so the next one starts where the lexer went on from
[[nodiscard]] auto spanned(const syntax::token_t& token, std::string_view text) -> lexed_token {
    // A multiline string's slice leaves out the marker of its first line
    const usize marker{token.type == token_type_t::MULTILINE_STRING ? 2UZ : 0UZ};
    const auto  start{static_cast<usize>(token.slice.data() - text.data()) - marker};
    return {.type = token.type, .start = start, .end = start + marker + token.slice.size()};
}

} // namespace

auto lex_tokens(std::string_view text) -> lexed_tokens {
    PROFILE_FUNCTION();
    lexed_tokens  tokens;
    syntax::lexer lexer{text};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        if (is_comment(token.type)) { continue; }
        tokens.emplace_back(spanned(token, text));
    }
    return tokens;
}

auto lex_tokens(const module_t& module) -> lexed_tokens {
    PROFILE_FUNCTION();
    const std::string_view text{module.source};
    lexed_tokens           tokens;
    for (const auto& token : module.tokens()) {
        if (is_comment(token.type)) { continue; }
        tokens.emplace_back(spanned(token, text));
    }
    return tokens;
}

auto relex_tokens(std::string_view old_text, const lexed_tokens& old, std::string_view text)
    -> lexed_tokens {
    PROFILE_FUNCTION();
    // How far past the next token's start the lexer may look to end the one before it
    constexpr usize LOOKAHEAD{4};
    const auto      prefix{
        static_cast<usize>(std::ranges::mismatch(old_text, text).in1 - old_text.begin())};
    const auto shortest{std::min(old_text.size(), text.size())};
    usize      suffix{0};
    while (suffix < shortest - prefix &&
           old_text[old_text.size() - 1 - suffix] == text[text.size() - 1 - suffix]) {
        ++suffix;
    }

    // A token read wholly in the shared start, as its follower shows, reads the same again
    auto head{std::ranges::partition_point(
        old, [&](const lexed_token& token) { return token.start + LOOKAHEAD <= prefix; })};
    if (head != old.begin()) { --head; }
    // The lexer reads digits after a `.` as an element index, so it starts no later than the `.`
    while (head != old.begin() && std::prev(head)->type == token_type_t::DOT) { --head; }
    lexed_tokens tokens{old.begin(), head};
    const auto   from{tokens.empty() ? 0UZ : tokens.back().end};

    // Between tokens the lexer keeps only whether the last one was a `.`
    const auto after_dot{[](const lexed_tokens& read, lexed_tokens::const_iterator next) {
        return next != read.begin() && std::prev(next)->type == token_type_t::DOT;
    }};
    auto rest{std::ranges::lower_bound(old, old_text.size() - suffix, {}, &lexed_token::start)};
    syntax::lexer lexer{stdx::string::substr(text, from)};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        if (is_comment(token.type)) { continue; }
        const auto now{spanned(token, text)};
        const auto start{now.start};
        if (start >= text.size() - suffix) {
            const auto old_start{old_text.size() - (text.size() - start)};
            while (rest != old.end() && rest->start < old_start) { ++rest; }
            if (rest != old.end() && rest->start == old_start &&
                after_dot(old, rest) == after_dot(tokens, tokens.end())) {
                for (; rest != old.end(); ++rest) {
                    const auto size{rest->end - rest->start};
                    const auto moved{text.size() - (old_text.size() - rest->start)};
                    tokens.emplace_back<lexed_token>({rest->type, moved, moved + size});
                }
                return tokens;
            }
        }
        tokens.emplace_back(now);
    }
    return tokens;
}

auto changed_bodies(const source_file&       before,
                    const ast::AST&          before_ast,
                    const lexed_tokens&      before_tokens,
                    const source_file&       after,
                    const ast::AST&          after_ast,
                    const comptime_read_set& read) -> stdx::option<body_changes> {
    PROFILE_FUNCTION();
    const auto          after_tokens{relex_tokens(before, before_tokens, after)};
    const module_tokens was{before, before_ast, read, before_tokens};
    const module_tokens is{after, after_ast, read, after_tokens};
    const auto          old_bodies{was.elided_bodies()};
    const auto          new_bodies{is.elided_bodies()};
    const auto          old_tokens{was.tokens()};
    const auto          new_tokens{is.tokens()};
    if (old_bodies.size() != new_bodies.size()) { return stdx::none; }

    body_changes changes;
    const auto   same{[&](const lexed_token& a, const lexed_token& b) {
        return a.type == b.type && was.text_of(a) == is.text_of(b);
    }};
    const auto   keep{[&](const lexed_token& a, const lexed_token& b) {
        changes.kept.emplace_back<kept_token>(
            {.old_start = a.start, .new_start = b.start, .size = a.end - a.start});
    }};
    // How many tokens from `at` on lie inside `body`
    const auto within{[](gsl::span<const lexed_token> tokens, usize at, const stretch& body) {
        usize count{0};
        while (at + count < tokens.size() && body.holds(tokens[at + count])) { ++count; }
        return count;
    }};

    usize old_at{0};
    usize new_at{0};
    usize body{0};
    while (old_at < old_tokens.size() && new_at < new_tokens.size()) {
        const bool opens{body < old_bodies.size() && old_bodies[body].holds(old_tokens[old_at])};
        if (!opens) {
            // A token every other module may have read
            if (!same(old_tokens[old_at], new_tokens[new_at])) { return stdx::none; }
            keep(old_tokens[old_at++], new_tokens[new_at++]);
            continue;
        }

        if (!new_bodies[body].holds(new_tokens[new_at])) { return stdx::none; }
        const auto old_count{within(old_tokens, old_at, old_bodies[body])};
        const auto new_count{within(new_tokens, new_at, new_bodies[body])};
        const auto old_body{old_tokens.subspan(old_at, old_count)};
        const auto new_body{new_tokens.subspan(new_at, new_count)};
        if (std::ranges::equal(old_body, new_body, same)) {
            for (usize i{0}; i < old_count; ++i) { keep(old_body[i], new_body[i]); }
        } else {
            changes.bodies.emplace_back<body_changes::body>(
                {.owner = *new_bodies[body].owner,
                 .at    = {.old_start = old_bodies[body].start,
                           .old_end   = old_bodies[body].end,
                           .new_start = new_bodies[body].start,
                           .new_end   = new_bodies[body].end}});
        }
        old_at += old_count;
        new_at += new_count;
        ++body;
    }
    if (old_at != old_tokens.size() || new_at != new_tokens.size()) { return stdx::none; }
    return changes;
}

auto fingerprint(const source_file& source, const ast::AST& ast, const comptime_read_set& read)
    -> fingerprints {
    PROFILE_FUNCTION();
    const module_tokens tokens{source, ast, read};
    return {.interface = tokens.interface(), .impls = tokens.impls()};
}

} // namespace ghoti::mod
