#include "compiler/module/fingerprint.hh"

#include <algorithm>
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

    [[nodiscard]] auto holds(const stretch& other) const noexcept -> bool {
        return start <= other.start && other.end <= end;
    }
};

struct lexed_token {
    token_type_t type;
    stretch      at;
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
        : source_{source}, ast_{ast}, read_{read}, text_{std::string_view{source}} {
        syntax::lexer lexer{text_};
        for (auto token{lexer.advance()}; token.type != token_type_t::END;
             token = lexer.advance()) {
            if (is_comment(token.type)) { continue; }
            const auto start{static_cast<usize>(token.slice.data() - text_.data())};
            tokens_.emplace_back<lexed_token>({token.type, {start, start + token.slice.size()}});
        }
    }

    [[nodiscard]] auto interface() const -> u64 {
        const auto           elided{elided_bodies()};
        string_utils::digest hash;
        auto                 next{elided.begin()};
        for (const auto& token : tokens_) {
            while (next != elided.end() && next->end <= token.at.start) { ++next; }
            if (next != elided.end() && next->holds(token.at)) {
                // One marker per body, at its opening brace
                if (token.at.start == next->start) { hash.add(ELIDED); }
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

  private:
    static constexpr std::string_view ELIDED{"\x01"};
    static constexpr std::string_view SEPARATOR{"\x02"};

  private:
    template <typename ID> [[nodiscard]] auto span_of(ID id) const -> stretch {
        return {source_.offset_of(ast_.location_of(id)),
                source_.offset_of(ast_.end_location_of(id))};
    }

    [[nodiscard]] auto tokens_in(stretch within) const -> gsl::span<const lexed_token> {
        const auto first{std::ranges::lower_bound(
            tokens_, within.start, {}, [](const auto& t) { return t.at.start; })};
        const auto last{std::ranges::lower_bound(
            tokens_, within.end, {}, [](const auto& t) { return t.at.start; })};
        const auto from{static_cast<usize>(first - tokens_.begin())};
        return gsl::span<const lexed_token>{tokens_}.subspan(from,
                                                             static_cast<usize>(last - first));
    }

    auto add(string_utils::digest& hash, const lexed_token& token) const -> void {
        hash.add(stdx::string::substr(text_, token.at.start, token.at.end - token.at.start))
            .add(SEPARATOR);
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

    [[nodiscard]] auto text_of(const lexed_token& token) const -> std::string_view {
        return stdx::string::substr(text_, token.at.start, token.at.end - token.at.start);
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
        const stretch signature{span_of(id).start, span_of(*fn.body).start};
        return std::ranges::none_of(tokens_in(signature),
                                    [](const auto& t) { return is_generic_marker(t.type); });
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
            bodies.emplace_back(span_of(*fn.body));
        }
        for (const auto id : ast_.nodes_of<ast::test_stmt>()) {
            bodies.emplace_back(span_of(ast_.get_as<ast::test_stmt>(id).block));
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

  private:
    const source_file&       source_;
    const ast::AST&          ast_;
    const comptime_read_set& read_;
    std::string_view         text_;
    std::vector<lexed_token> tokens_;
};

} // namespace

auto fingerprint(const source_file& source, const ast::AST& ast, const comptime_read_set& read)
    -> fingerprints {
    PROFILE_FUNCTION();
    const module_tokens tokens{source, ast, read};
    return {.interface = tokens.interface(), .impls = tokens.impls()};
}

} // namespace ghoti::mod
