#include "driver/cmd/lsp/syntax_ranges.hh"

#include <algorithm>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/ast.hh"
#include "ast/parser.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::lsp {

namespace {

using syntax::token_type_t;

struct fold {
    usize            start;
    usize            end;
    std::string_view kind; // empty for a plain region
};

// A run of whole lines, like consecutive comments or imports, folded once it spans two
class line_run {
  public:
    explicit line_run(std::string_view kind) : kind_{kind} {}

    // Takes `start..end` into the run if it follows on, else closes the run and starts another
    auto add(usize start, usize end, std::vector<fold>& out) -> void {
        if (!run_ || start > run_->end + 1) {
            close(out);
            run_ = fold{.start = start, .end = end, .kind = kind_};
            return;
        }
        run_->end = std::max(run_->end, end);
    }

    auto close(std::vector<fold>& out) -> void {
        if (run_ && run_->end > run_->start) { out.push_back(*run_); }
        run_ = stdx::none;
    }

  private:
    std::string_view   kind_;
    stdx::option<fold> run_;
};

[[nodiscard]] auto is_comment(token_type_t type) -> bool {
    return type == token_type_t::COMMENT || type == token_type_t::DOC_COMMENT ||
           type == token_type_t::MODULE_DOC_COMMENT;
}

[[nodiscard]] auto closer_of(token_type_t open) -> token_type_t {
    switch (open) {
    case token_type_t::LPAREN:      return token_type_t::RPAREN;
    case token_type_t::LBRACKET:
    case token_type_t::AT_LBRACKET: return token_type_t::RBRACKET;
    default:                        return token_type_t::RBRACE;
    }
}

// Every node's and written type's span in a recovered parse of `text`
[[nodiscard]] auto syntax_spans(std::string_view text) -> std::vector<source_span> {
    ast::parser parser{text};
    parser.enable_recovery();
    ghoti::arena arena;
    ast::AST     tree;
    DISCARD(parser.consume(tree, arena));

    std::vector<source_span> spans;
    for (const auto id : tree.all_nodes()) {
        spans.push_back({tree.location_of(id), tree.end_location_of(id)});
    }
    for (usize i{0}; i < tree.get_pool_sizes().types_size; ++i) {
        spans.push_back({tree.type_location_at(i), tree.type_end_location_at(i)});
    }
    return spans;
}

[[nodiscard]] auto contains(source_span outer, source_span inner) -> bool {
    return outer.start <= inner.start && inner.end <= outer.end;
}

} // namespace

auto folding_ranges(std::string_view text) -> json {
    PROFILE_FUNCTION();
    std::vector<fold>            folds;
    std::vector<syntax::token_t> open;
    line_run                     comments{"comment"};
    line_run                     imports{"imports"};

    stdx::option<usize> previous_end_line;
    bool                pub_heads_line{false};
    stdx::option<usize> import_line;
    syntax::lexer       lexer{text};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        const auto span{span_info<syntax::token_t>::get(token)};
        const bool first{!previous_end_line || token.line > *previous_end_line};
        previous_end_line = span.end.line;

        if (is_comment(token.type)) {
            if (first) {
                comments.add(token.line, token.line, folds);
            } else {
                comments.close(folds);
            }
            continue;
        }
        comments.close(folds);

        // `pub(mod)` and `pub(package)` lead a line as `pub` does
        const bool in_level{token.type == token_type_t::LPAREN ||
                            token.type == token_type_t::RPAREN || token.slice == "mod" ||
                            token.slice == "package"};
        if (pub_heads_line && in_level) { continue; }

        // An import statement, `pub` or not, heading its line, and anything else heading one
        const bool after_pub{
            std::exchange(pub_heads_line, first && token.type == token_type_t::PUBLIC)};
        if (token.type == token_type_t::IMPORT && (first || after_pub)) {
            import_line = token.line;
        } else if (import_line && token.type == token_type_t::SEMICOLON) {
            imports.add(*import_line, token.line, folds);
            import_line = stdx::none;
        } else if (!import_line && ((first && !pub_heads_line) || after_pub)) {
            imports.close(folds);
        }

        if (span.end.line > token.line) {
            folds.push_back({.start = token.line, .end = span.end.line, .kind = {}});
        }
        switch (token.type) {
        case token_type_t::LPAREN:
        case token_type_t::LBRACE:
        case token_type_t::LBRACKET:
        case token_type_t::AT_LBRACKET: open.push_back(token); continue;
        case token_type_t::RPAREN:
        case token_type_t::RBRACE:
        case token_type_t::RBRACKET:    break;
        default:                        continue;
        }

        // A stray closer matches the nearest opener of its kind, dropping the ones left open
        const auto opener{std::ranges::find_if(open.rbegin(), open.rend(), [&](const auto& o) {
            return closer_of(o.type) == token.type;
        })};
        if (opener == open.rend()) { continue; }
        const auto start{opener->line};
        open.erase(std::prev(opener.base()), open.end());

        // The closing line stays in view
        if (token.line > start + 1) {
            folds.push_back({.start = start, .end = token.line - 1, .kind = {}});
        }
    }
    comments.close(folds);
    imports.close(folds);

    // One fold per starting line, the longest, as `call(.{` opens two on one line
    std::ranges::sort(folds, [](const fold& a, const fold& b) {
        return a.start != b.start ? a.start < b.start : a.end > b.end;
    });
    auto                ranges = json::array();
    stdx::option<usize> last_start;
    for (const auto& f : folds) {
        if (last_start == f.start) { continue; }
        last_start = f.start;
        json range{{"startLine", f.start}, {"endLine", f.end}};
        if (!f.kind.empty()) { range.set("kind", std::string{f.kind}); }
        ranges.push_back(std::move(range));
    }
    return ranges;
}

auto selection_ranges(std::string_view text, gsl::span<const source_location> at) -> json {
    PROFILE_FUNCTION();
    const source_file source{text};
    auto              spans{syntax_spans(text)};
    spans.push_back({{0, 0}, source.location_of(text.size())});

    // Innermost first: a later start, then an earlier end
    std::ranges::sort(spans, [](const source_span& a, const source_span& b) {
        return a.start != b.start ? a.start > b.start : a.end < b.end;
    });

    auto ranges = json::array();
    for (const auto target : at) {
        std::vector<source_span> chain;
        for (const auto& span : spans) {
            if (!(span.start <= target && target <= span.end)) { continue; }
            if (!chain.empty() && (span == chain.back() || !contains(span, chain.back()))) {
                continue;
            }
            chain.push_back(span);
        }

        json selection;
        for (const auto& span : chain | std::views::reverse) {
            json inner{{"range",
                        {{"start", client_position(source, span.start)},
                         {"end", client_position(source, span.end)}}}};
            if (!selection.is_null()) { inner.set("parent", std::move(selection)); }
            selection = std::move(inner);
        }
        ranges.push_back(std::move(selection));
    }
    return ranges;
}

} // namespace ghoti::lsp
