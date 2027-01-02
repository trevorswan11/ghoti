#include "ast/formatter.hh"

#include <algorithm>
#include <cctype>
#include <functional>
#include <limits>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "syntax/doc.hh"
#include "syntax/keywords.hh"
#include "syntax/layout_engine.hh"
#include "syntax/lexer.hh"
#include "syntax/operators.hh"
#include "syntax/precedence.hh"
#include "syntax/token_type.hh"
#include "syntax/trvia.hh"
#include <gsl/span>
#include <gsl/util>

namespace ghoti::ast {

namespace {

// Re-encodes `name` as a raw identifier `@"..."`, escaping chars when necessary
auto raw_identifier(std::string_view name) -> std::string {
    std::string out{"@\""};
    for (const char c : name) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"':  out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\0': out += "\\0"; break;
        default:   out.push_back(c); break;
        }
    }
    out.push_back('"');
    return out;
}

auto operator_spelling(syntax::token_type_t tt) -> std::string_view {
    const auto spelling{syntax::get_operator_opt(tt)};
    ASSERT(spelling, "Unrecognized operator");
    return *spelling;
}

auto modifier_prefix(type_modifier mod) -> std::string_view {
    using m = type_modifier::modifier;
    switch (mod.get_raw()) {
    case m::VALUE:    return "";
    case m::REF:      return "&";
    case m::MUT_REF:  return "&mut ";
    case m::PTR:      return "^";
    case m::MUT_PTR:  return "^mut ";
    case m::VOLATILE: return "volatile ";
    case m::POLY_REF: return "&mut? ";
    case m::POLY_PTR: return "^mut? ";
    default:          UNREACHABLE("Unrecognized type modifier");
    }
}

auto asm_option_spelling(asm_expr::option opt) -> std::string_view {
    switch (opt) {
    case asm_expr::option::VOLATILE:    return "volatile";
    case asm_expr::option::NORETURN:    return "noreturn";
    case asm_expr::option::INTEL:       return "intel";
    case asm_expr::option::ATT:         return "att";
    case asm_expr::option::ALIGN_STACK: return "align_stack";
    default:                            UNREACHABLE("Unrecognized asm option"); ;
    }
}

// Whether `comment` is `// ghoti fmt: <state>`, ignoring surrounding spaces
[[nodiscard]] auto is_fmt_marker(std::string_view comment, std::string_view state) -> bool {
    constexpr std::string_view prefix{"ghoti fmt:"};
    if (!comment.starts_with("//")) { return false; }
    comment = stdx::string::trim(stdx::string::substr(comment, 2));
    if (!comment.starts_with(prefix)) { return false; }
    return stdx::string::trim_left(stdx::string::substr(comment, prefix.size())) == state;
}

// The first `@cfg` group position after item `i`, where an off region over the items must stop
template <typename Group>
[[nodiscard]] auto next_cfg_position(const std::vector<Group>& groups, usize item_count, usize i)
    -> usize {
    usize position{item_count};
    for (const auto& group : groups) {
        if (group.position > i) { position = std::min(position, group.position); }
    }
    return position;
}

// A word operator (`&mut`, and `&mut?`) is spaced off its operand like a keyword
[[nodiscard]] auto prefix_needs_gap(std::string_view op) -> bool {
    if (op.ends_with("mut?")) { return true; }
    return !op.empty() && (std::isalnum(static_cast<u8>(op.back())) != 0);
}

} // namespace

auto formatter::init_trivia() -> void {
    if (source_.empty()) { return; }

    // Line breaks as the lexer counts them: `\n`, `\r\n`, or a lone `\r`
    line_starts_.emplace_back(0);
    for (usize i{0}; i < source_.size(); ++i) {
        const auto c{source_[i]};
        if (c == '\n' || (c == '\r' && (i + 1 >= source_.size() || source_[i + 1] != '\n'))) {
            line_starts_.emplace_back(i + 1);
        }
    }

    syntax::lexer lex{source_};
    usize         prev_line{0};
    bool          first{true};

    while (true) {
        const auto enriched{lex.advance_enriched()};
        const auto leading_start{comments_.size()};

        for (const auto& t : enriched.leading_trivia) {
            if (t.kind == syntax::trivia_kind::LINE_COMMENT) {
                bool has_blank{false};
                if (!first && t.line > prev_line + 1) { has_blank = true; }
                comments_.emplace_back<comment_item>({
                    .text              = t.slice,
                    .line              = t.line,
                    .col               = t.col,
                    .is_trailing       = false,
                    .is_leading_blank  = has_blank,
                    .is_trailing_blank = false,
                    .consumed          = false,
                });
                prev_line = t.line;
                first     = false;
            }
        }

        if (enriched.token.type == syntax::token_type_t::END) { break; }

        if (comments_.size() > leading_start && enriched.token.line > comments_.back().line + 1) {
            comments_.back().is_trailing_blank = true;
        }

        prev_line = enriched.token.line;
        first     = false;

        for (const auto& t : enriched.trailing_trivia) {
            if (t.kind == syntax::trivia_kind::LINE_COMMENT) {
                comments_.emplace_back<comment_item>({
                    .text              = t.slice,
                    .line              = t.line,
                    .col               = t.col,
                    .is_trailing       = true,
                    .is_leading_blank  = false,
                    .is_trailing_blank = false,
                    .consumed          = false,
                });
                prev_line = t.line;
            }
        }
    }
}

auto formatter::consume_leading_comments(usize before_line, bool allow_leading_blank)
    -> syntax::doc_id {
    if (comment_idx_ >= comments_.size()) { return doc_manager_.nil(); }

    std::vector<syntax::doc_id> docs;
    bool                        blank_after{false};
    while (comment_idx_ < comments_.size()) {
        const auto& c{comments_[comment_idx_]};
        if (c.line >= before_line) { break; }
        if (!c.consumed) {
            comments_[comment_idx_].consumed = true;
            // A blank line before the first comment of a leading group is kept only when the
            // caller says a sibling precedes it (mid-stream), matching consume_dangling_comments.
            if (c.is_leading_blank && (!docs.empty() || allow_leading_blank)) {
                docs.emplace_back(doc_manager_.hard_line());
            }
            docs.emplace_back(doc_manager_.text(c.text));
            docs.emplace_back(doc_manager_.hard_line());
            blank_after = c.is_trailing_blank;
        }
        ++comment_idx_;
    }
    if (docs.empty()) { return doc_manager_.nil(); }
    if (blank_after) { docs.emplace_back(doc_manager_.hard_line()); }
    return doc_manager_.concat(std::move(docs));
}

auto formatter::consume_trailing_comment(usize line) -> syntax::doc_id {
    for (usize i{comment_idx_}; i < comments_.size(); ++i) {
        auto& c{comments_[i]};
        if (c.line > line) { break; }
        if (c.line == line && c.is_trailing && !c.consumed) {
            c.consumed = true;
            while (comment_idx_ < comments_.size() && comments_[comment_idx_].consumed) {
                ++comment_idx_;
            }
            return doc_manager_.line_suffix(
                doc_manager_.concat({doc_manager_.text(" "), doc_manager_.text(c.text)}));
        }
    }
    return doc_manager_.nil();
}

auto formatter::consume_own_trailing(usize end, stdx::opt_size next) -> syntax::doc_id {
    return next && *next <= end ? doc_manager_.nil() : consume_trailing_comment(end);
}

auto formatter::consume_dangling_comments(usize brace_line, stdx::opt_size brace_col)
    -> syntax::doc_id {
    if (comment_idx_ >= comments_.size()) { return doc_manager_.nil(); }

    std::vector<syntax::doc_id> docs;
    while (comment_idx_ < comments_.size()) {
        const auto& c{comments_[comment_idx_]};
        if (c.line > brace_line || (c.line == brace_line && brace_col && c.col > *brace_col)) {
            break;
        }
        if (!c.consumed) {
            comments_[comment_idx_].consumed = true;
            if (!docs.empty()) {
                docs.emplace_back(doc_manager_.hard_line());
                if (c.is_leading_blank) { docs.emplace_back(doc_manager_.hard_line()); }
            }
            docs.emplace_back(doc_manager_.text(c.text));
        }
        ++comment_idx_;
    }
    if (docs.empty()) { return doc_manager_.nil(); }
    return doc_manager_.concat(std::move(docs));
}

auto formatter::consume_remaining_comments() -> syntax::doc_id {
    if (comment_idx_ >= comments_.size()) { return doc_manager_.nil(); }

    std::vector<syntax::doc_id> docs;
    while (comment_idx_ < comments_.size()) {
        const auto& c{comments_[comment_idx_]};
        if (!c.consumed) {
            comments_[comment_idx_].consumed = true;
            if (c.is_leading_blank) { docs.emplace_back(doc_manager_.hard_line()); }
            docs.emplace_back(doc_manager_.text(c.text));
            docs.emplace_back(doc_manager_.hard_line());
        }
        ++comment_idx_;
    }
    if (docs.empty()) { return doc_manager_.nil(); }
    return doc_manager_.concat(std::move(docs));
}

auto formatter::first_line(node_id expr) const -> usize {
    while (ast_.paren_depth_of(expr) == 0) {
        if (const auto call{ast_.get_as_opt<call_expr>(expr)}; call && !call->modifier) {
            expr = node_id{call->function};
        } else if (const auto dot{ast_.get_as_opt<dot_expr>(expr)}) {
            expr = node_id{dot->object};
        } else if (const auto index{ast_.get_as_opt<index_expr>(expr)}) {
            expr = node_id{index->array};
        } else if (const auto unwrap{ast_.get_as_opt<unwrap_expr>(expr)}) {
            expr = node_id{unwrap->operand};
        } else if (const auto await{ast_.get_as_opt<await_expr>(expr)}) {
            expr = node_id{await->operand};
        } else if (const auto binary{ast_.get_as_opt<binary_expr>(expr)}) {
            expr = node_id{binary->lhs};
        } else {
            break;
        }
    }
    return ast_.location_of(expr).line;
}

auto formatter::consume_operator_comment(usize operator_line, node_id rhs) -> syntax::doc_id {
    if (first_line(rhs) <= operator_line) { return doc_manager_.nil(); }
    return consume_trailing_comment(operator_line);
}

auto formatter::operand_break(syntax::doc_id operator_comment) -> syntax::doc_id {
    if (operator_comment == doc_manager_.nil()) { return doc_manager_.line(); }
    return doc_manager_.concat({operator_comment, doc_manager_.hard_line()});
}

auto formatter::find_fmt_marker(usize from, usize before_line, std::string_view state) const
    -> stdx::option<usize> {
    for (usize i{from}; i < comments_.size() && comments_[i].line < before_line; ++i) {
        const auto& c{comments_[i]};
        if (!c.consumed && !c.is_trailing && is_fmt_marker(c.text, state)) { return i; }
    }
    return stdx::none;
}

auto formatter::written_raw(explicit_type_id id) const -> bool {
    const auto& end{ast_.end_location_of(id)};
    if (end.line >= line_starts_.size()) { return false; }
    auto at{line_starts_[end.line] + end.column};
    // The name comes before the regions written after it
    if (!ast_.region_args_of(id).empty()) { at = source_.rfind('<', at); }
    return at > 0 && at <= source_.size() && source_[at - 1] == '"';
}

auto formatter::dot_follows(const source_location& from, std::string_view op) const -> bool {
    if (from.line >= line_starts_.size()) { return false; }
    auto       at{line_starts_[from.line] + from.column};
    const auto skip{[&](std::string_view chars) {
        while (at < source_.size() && chars.contains(source_[at])) { ++at; }
    }};

    // Past the closing parentheses and blanks before the operator, then past it and its blanks
    skip(" \t\r\n)");
    if (!stdx::string::substr(source_, std::min(at, source_.size())).starts_with(op)) {
        return false;
    }
    at += op.size();
    skip(" \t\r\n");
    return at < source_.size() && source_[at] == '.';
}

auto formatter::continues_after_semicolon(const expr_stmt& stmt) const -> bool {
    const auto& from{ast_.end_location_of(stmt.expression)};
    if (!stmt.terminated || from.line >= line_starts_.size()) { return false; }
    auto       at{line_starts_[from.line] + from.column};
    const auto skip{[&] {
        while (at < source_.size()) {
            if (std::string_view{" \t\r\n"}.contains(source_[at])) {
                ++at;
            } else if (stdx::string::substr(source_, at).starts_with("//")) {
                while (at < source_.size() && source_[at] != '\n') { ++at; }
            } else {
                break;
            }
        }
    }};

    // Past the statement's own `;`, then anything but a closing token would extend the arm
    skip();
    if (at >= source_.size() || source_[at] != ';') { return false; }
    ++at;
    skip();
    return at < source_.size() && !std::string_view{")]},;"}.contains(source_[at]);
}

auto formatter::source_lines(usize first, usize last) const -> std::string_view {
    ASSERT(first <= last && last < line_starts_.size(), "Source line out of range");
    const auto begin{line_starts_[first]};
    const auto end{last + 1 < line_starts_.size() ? line_starts_[last + 1] : source_.size()};
    auto       text{stdx::string::substr(source_, begin, end - begin)};
    if (text.ends_with('\n')) { text.remove_suffix(1); }
    if (text.ends_with('\r')) { text.remove_suffix(1); }
    return text;
}

auto formatter::before_unopened_close(std::string_view text) -> std::string_view {
    syntax::lexer lex{text};
    usize         depth{0};
    for (const auto& token : lex) {
        switch (token.type) {
        case syntax::token_type_t::LPAREN:
        case syntax::token_type_t::LBRACE:
        case syntax::token_type_t::LBRACKET:
        case syntax::token_type_t::AT_LBRACKET: ++depth; break;
        case syntax::token_type_t::RPAREN:
        case syntax::token_type_t::RBRACE:
        case syntax::token_type_t::RBRACKET:    {
            if (depth == 0) {
                const auto at{static_cast<usize>(token.slice.data() - text.data())};
                const auto end{text.substr(0, at).find_last_not_of(" \t\r\n")};
                return stdx::string::substr(text, 0, end + 1);
            }
            --depth;
            break;
        }
        default: break;
        }
    }
    return text;
}

template <typename StartLine, typename EndLine>
auto formatter::take_verbatim_region(usize       first,
                                     usize       boundary,
                                     StartLine&& start_line,
                                     EndLine&&   end_line,
                                     usize       limit_line,
                                     bool allow_leading_blank) -> stdx::option<verbatim_region> {
    if (first >= boundary) { return stdx::none; }
    const auto off{find_fmt_marker(comment_idx_, start_line(first), "off")};
    if (!off) { return stdx::none; }
    const auto off_line{comments_[*off].line};
    const auto on{find_fmt_marker(*off + 1, std::numeric_limits<usize>::max(), "on")};
    const auto on_line{on ? comments_[*on].line : std::numeric_limits<usize>::max()};
    // Both markers before the item leave nothing to keep
    if (on_line < start_line(first)) { return stdx::none; }

    usize last{first};
    while (last + 1 < boundary && start_line(last + 1) < on_line) { ++last; }
    const auto next_start{last + 1 < boundary ? start_line(last + 1) : limit_line};
    const auto last_line{on_line < next_start ? std::max(end_line(last), on_line) : end_line(last)};

    // Even an empty text would print the pending indent the source lines replace
    std::vector<syntax::doc_id> docs;
    const auto                  leading{consume_leading_comments(off_line, allow_leading_blank)};
    if (leading != doc_manager_.nil()) { docs.emplace_back(leading); }
    if (comments_[*off].is_leading_blank &&
        (leading != doc_manager_.nil() || allow_leading_blank)) {
        docs.emplace_back(doc_manager_.hard_line());
    }
    // The last line may close what the items are in, and go on with what follows that
    const auto text{before_unopened_close(source_lines(off_line, last_line))};
    docs.emplace_back(doc_manager_.verbatim(text));

    // Everything inside, the closing marker included, is part of the source text
    const auto* const text_end{text.data() + text.size()};
    while (comment_idx_ < comments_.size() && comments_[comment_idx_].line <= last_line &&
           comments_[comment_idx_].text.data() < text_end) {
        comments_[comment_idx_++].consumed = true;
    }
    return verbatim_region{
        .doc      = doc_manager_.concat(std::move(docs)),
        .items    = last - first + 1,
        .end_line = last_line,
    };
}

template <typename StartLine, typename EndLine, typename Render>
auto formatter::format_commented_items(usize       count,
                                       usize       close_line,
                                       StartLine&& start_line,
                                       EndLine&&   end_line,
                                       Render&&    render,
                                       bool        keep_blanks) -> commented_items {
    commented_items list;
    list.items.reserve(count);
    list.trailers.reserve(count);
    for (usize i{0}; i < count; ++i) {
        // Leading comments go first: rendering the item consumes the comments inside it
        const auto leading{consume_leading_comments(start_line(i), i != 0)};
        auto       item{render(i)};

        // A comment on the item's last line belongs to the item only when nothing follows there
        const auto end{end_line(i)};
        const auto next{i + 1 < count ? start_line(i + 1) : close_line};
        const auto trailing{next > end ? consume_trailing_comment(end) : doc_manager_.nil()};

        if (leading != doc_manager_.nil()) {
            item = doc_manager_.concat({leading, item});
        } else if (keep_blanks && i != 0 && blank_line_within(end_line(i - 1), start_line(i))) {
            item              = doc_manager_.concat({doc_manager_.hard_line(), item});
            list.has_comments = true;
        }
        list.has_comments |= leading != doc_manager_.nil() || trailing != doc_manager_.nil();
        list.items.emplace_back(item);
        list.trailers.emplace_back(trailing);
    }
    if (count == 0) { return list; }

    // A line comment can't share the closing delimiter's line ahead of it
    const auto dangling{consume_dangling_comments(close_line, 0)};
    if (dangling != doc_manager_.nil()) {
        list.trailers.back() =
            doc_manager_.concat({list.trailers.back(), doc_manager_.hard_line(), dangling});
        list.has_comments = true;
    }
    return list;
}

auto formatter::any_item_breaks(const commented_items& list) const -> bool {
    return std::ranges::any_of(
        list.items, [&](syntax::doc_id item) { return doc_manager_.contains_hard_break(item); });
}

auto formatter::commented_delimited(std::string_view open,
                                    std::string_view close,
                                    commented_items  list,
                                    bool             pad,
                                    bool             trailing_comma,
                                    list_break       force_break) -> syntax::doc_id {
    return doc_manager_.delimited(open,
                                  close,
                                  std::move(list.items),
                                  std::move(list.trailers),
                                  pad,
                                  trailing_comma,
                                  force_break || list.has_comments,
                                  force_break && !list.has_comments,
                                  force_break.list);
}

auto formatter::settled(const AST& ast, std::string_view source, u16 max_width, u16 indent_spaces)
    -> std::string {
    // Lays out again with each list it broke kept broken, as its trailing comma read back would
    constexpr usize MAX_PASSES{4};
    broken_lists    kept_broken;
    std::string     formatted;
    // The source is lexed for its comments once, however many times it is laid out
    std::ostringstream first;
    auto               kept{formatter{ast, first, max_width, indent_spaces, source}.take_trivia()};
    for (usize pass{0}; pass < MAX_PASSES; ++pass) {
        std::ostringstream out;
        formatter          once{ast, out, max_width, indent_spaces, source, std::move(kept)};
        once.kept_broken_.emplace(kept_broken);
        once.format();
        formatted = out.str();
        kept      = once.take_trivia();

        const auto before{kept_broken.size()};
        kept_broken.insert(once.newly_broken_.begin(), once.newly_broken_.end());
        if (kept_broken.size() == before) { break; }
    }
    return formatted;
}

auto formatter::settled_by_reparsing(const AST&       ast,
                                     std::string_view source,
                                     u16              max_width,
                                     u16              indent_spaces) -> std::string {
    constexpr usize    MAX_PASSES{4};
    std::ostringstream first;
    formatter{ast, first, max_width, indent_spaces, source}.format();
    std::string formatted{first.str()};
    std::string previous{source};
    for (usize pass{1}; pass < MAX_PASSES && formatted != previous; ++pass) {
        ghoti::arena arena;
        AST          reparsed;
        ast::parser  parser{formatted};
        // Output that doesn't parse is left for the caller's meaning check to report
        if (!parser.consume(reparsed, arena).empty()) { break; }

        std::ostringstream again;
        formatter{reparsed, again, max_width, indent_spaces, formatted}.format();
        previous = std::exchange(formatted, again.str());
    }
    return formatted;
}

auto formatter::format() -> void {
    std::vector<node_id>  roots{ast_.get_roots().begin(), ast_.get_roots().end()};
    stdx::option<node_id> previous;

    // A file's `@cfg(...);` stands alone, and the statements it gates are laid out as roots
    if (roots.size() == 1) {
        if (const auto gate{ast_.get_as_opt<cfg_stmt>(roots.front())}; gate && gate->whole_file) {
            const auto id{roots.front()};
            const auto leading{consume_leading_comments(ast_.location_of(id).line, false)};
            if (leading != doc_manager_.nil()) { doc_manager_.add_root(leading); }
            auto       gate_doc{doc_manager_.concat({doc_manager_.text("@cfg ("),
                                                     format(*gate->arms.front().predicate),
                                                     doc_manager_.text(");")})};
            const auto trailing{consume_trailing_comment(ast_.end_location_of(id).line)};
            if (trailing != doc_manager_.nil()) {
                gate_doc = doc_manager_.concat({gate_doc, trailing});
            }
            doc_manager_.add_root(gate_doc);
            doc_manager_.add_root(doc_manager_.hard_line());
            previous = id;
            roots.clear();
            for (const auto item : gate->arms.front().items) { roots.emplace_back(*item); }
        }
    }

    const auto          root_start{[&](usize i) { return ast_.location_of(roots[i]).line; }};
    const auto          root_end{[&](usize i) { return ast_.end_location_of(roots[i]).line; }};
    stdx::option<usize> region_end;
    for (usize i{0}; i < roots.size(); ++i) {
        if (auto region{take_verbatim_region(i,
                                             roots.size(),
                                             root_start,
                                             root_end,
                                             std::numeric_limits<usize>::max(),
                                             previous.has_value())}) {
            doc_manager_.add_root(region->doc);
            doc_manager_.add_root(doc_manager_.hard_line());
            i += region->items - 1;
            previous   = roots[i];
            region_end = region->end_line;
            continue;
        }

        const auto  id{roots[i]};
        const auto& start_loc{ast_.location_of(id)};
        const auto& end_loc{ast_.end_location_of(id)};

        // A declaration after a `@cfg` group is always set apart by a blank line
        const bool after_cfg{previous && ast_.get_as_opt<cfg_stmt>(*previous).has_value()};
        const auto leading{consume_leading_comments(start_loc.line, previous && !after_cfg)};
        if (after_cfg || (previous && leading == doc_manager_.nil() &&
                          blank_line_after(*previous, region_end, id))) {
            doc_manager_.add_root(doc_manager_.hard_line());
        }
        if (leading != doc_manager_.nil()) { doc_manager_.add_root(leading); }
        region_end = stdx::none;

        auto       node_doc{format(id)};
        const auto next{i + 1 < roots.size() ? stdx::opt_size{root_start(i + 1)} : stdx::none};
        const auto trailing{consume_own_trailing(end_loc.line, next)};
        if (trailing != doc_manager_.nil()) {
            node_doc = doc_manager_.concat({node_doc, trailing});
        }

        doc_manager_.add_root(node_doc);
        doc_manager_.add_root(doc_manager_.hard_line());
        previous = id;
    }

    const auto remaining{consume_remaining_comments()};
    if (remaining != doc_manager_.nil()) { doc_manager_.add_root(remaining); }

    syntax::layout_engine solver{doc_manager_, max_width_, indent_spaces_};
    solver.render(out_);
    const auto broken{solver.newly_broken()};
    newly_broken_.assign(broken.begin(), broken.end());
}

auto formatter::format_callconv(calling_convention conv, bool is_explicit) -> syntax::doc_id {
    if (!is_explicit) { return doc_manager_.nil(); }
    return doc_manager_.owned(fmt::format(" callconv(.{})", calling_convention_name(conv)));
}

auto formatter::region_args_doc(gsl::span<const region_name> args) -> syntax::doc_id {
    if (args.empty()) { return doc_manager_.nil(); }
    return doc_manager_.owned(
        fmt::format("<'{}>", fmt::join(args | std::views::transform(&region_name::name), ", '")));
}

auto formatter::with_region_args(syntax::doc_id name, gsl::span<const region_name> args)
    -> syntax::doc_id {
    return args.empty() ? name : doc_manager_.concat({name, region_args_doc(args)});
}

auto formatter::keyword_doc(std::string_view              keyword,
                            gsl::span<const region_param> params,
                            std::string_view              tail) -> syntax::doc_id {
    if (params.empty()) { return doc_manager_.owned(fmt::format("{}{}", keyword, tail)); }
    return doc_manager_.concat(
        {doc_manager_.text(keyword), region_params_doc(params), doc_manager_.text(tail)});
}

auto formatter::region_params_doc(gsl::span<const region_param> params) -> syntax::doc_id {
    if (params.empty()) { return doc_manager_.nil(); }
    std::vector<std::string> items;
    items.reserve(params.size());
    for (const auto& param : params) {
        auto& item{items.emplace_back(fmt::format("'{}", param.region.name))};
        for (usize i{0}; i < param.bounds.size(); ++i) {
            item += fmt::format("{}'{}", i == 0 ? ": " : " + ", param.bounds[i].name);
        }
    }
    return doc_manager_.owned(fmt::format("<{}>", fmt::join(items, ", ")));
}

auto formatter::with_modifier(explicit_type_id id, syntax::doc_id base) -> syntax::doc_id {
    if (const auto region{ast_.borrow_region_of(id)}) {
        const auto mod{id.get_modifier()};
        return doc_manager_.concat({doc_manager_.owned(fmt::format("&'{} {}",
                                                                   region->name,
                                                                   mod.is_mutable_ref() ? "mut "
                                                                   : mod.is_poly_ref()  ? "mut? "
                                                                                        : "")),
                                    base});
    }
    const auto prefix{modifier_prefix(id.get_modifier())};
    if (prefix.empty()) { return base; }
    return doc_manager_.concat({doc_manager_.text(prefix), base});
}

auto formatter::blank_line_between(node_id before, node_id after) const -> bool {
    if (is_function_or_aggregate_node(before)) { return true; }
    return ast_.location_of(after).line > ast_.end_location_of(before).line + 1;
}

auto formatter::blank_line_after(node_id                    previous,
                                 const stdx::option<usize>& region_end,
                                 node_id                    next) const -> bool {
    if (region_end) { return ast_.location_of(next).line > *region_end + 1; }
    return blank_line_between(previous, next);
}

auto formatter::blank_line_within(usize above, usize below) const -> bool {
    for (usize line{above + 1}; line < below && line < line_starts_.size(); ++line) {
        if (source_lines(line, line).find_first_not_of(" \t\r") == std::string_view::npos) {
            return true;
        }
    }
    return false;
}

auto formatter::is_function_or_aggregate_node(node_id id) const -> bool {
    const auto is_aggregate = [this](auto id) {
        return ast_.get_as_opt<struct_expr>(id) || ast_.get_as_opt<union_expr>(id) ||
               ast_.get_as_opt<enum_expr>(id) || ast_.get_as_opt<interface_expr>(id);
    };

    if (ast_.get_as_opt<test_stmt>(id) || ast_.get_as_opt<impl_stmt>(id)) { return true; }
    if (ast_.get_as_opt<function_expr>(id) || is_aggregate(id)) { return true; }
    if (const auto decl{ast_.get_as_opt<decl_stmt>(id)}) {
        if (decl->value &&
            (ast_.get_as_opt<function_expr>(*decl->value) || is_aggregate(*decl->value))) {
            return true;
        }
        if (decl->explicit_type && is_aggregate(*decl->explicit_type)) { return true; }
    }
    if (const auto expr{ast_.get_as_opt<expr_stmt>(id)}) {
        if (ast_.get_as_opt<function_expr>(expr->expression) || is_aggregate(expr->expression)) {
            return true;
        }
    }
    return false;
}

auto formatter::alternatives_head(std::vector<syntax::doc_id>  alternatives,
                                  list_break                   force_break,
                                  stdx::option<syntax::doc_id> guard,
                                  std::string_view             arrow) -> syntax::doc_id {
    const auto guard_clause{
        guard ? doc_manager_.concat({doc_manager_.text("if "), *guard, doc_manager_.text(" ")})
              : doc_manager_.nil()};
    if (alternatives.size() == 1) {
        return doc_manager_.concat(
            {alternatives.front(), doc_manager_.text(" "), guard_clause, doc_manager_.text(arrow)});
    }

    // `a, b, c => ` when it fits on one line, else one alternative per line and `=>` on its own
    // A guard can't follow a trailing comma, which would read it as another alternative
    const auto sep{doc_manager_.concat({doc_manager_.text(","), doc_manager_.line()})};
    const auto trailer{guard ? doc_manager_.line()
                             : doc_manager_.if_break(doc_manager_.concat({doc_manager_.text(","),
                                                                          doc_manager_.line()}),
                                                     doc_manager_.text(" "))};
    return doc_manager_.concat({
        doc_manager_.group(
            doc_manager_.concat({doc_manager_.join(std::move(alternatives), sep), trailer}),
            force_break,
            false,
            guard ? stdx::option<syntax::written_list>{} : force_break.list),
        guard_clause,
        doc_manager_.text(arrow),
    });
}

auto formatter::cfg_arm_head(bool first, const stdx::option<expr_handle>& predicate)
    -> syntax::doc_id {
    std::vector<syntax::doc_id> parts;
    if (!first) { parts.emplace_back(doc_manager_.text(" else ")); }
    if (predicate) {
        parts.emplace_back(doc_manager_.text("@cfg ("));
        parts.emplace_back(format(*predicate));
        parts.emplace_back(doc_manager_.text(") "));
    }
    return doc_manager_.concat(std::move(parts));
}

auto formatter::empty_cfg_arm(const stdx::option<source_location>& close) -> syntax::doc_id {
    const auto dangling{close ? consume_dangling_comments(close->line, close->column)
                              : doc_manager_.nil()};
    if (dangling == doc_manager_.nil()) { return doc_manager_.text("{}"); }
    return doc_manager_.concat({
        doc_manager_.text("{"),
        doc_manager_.nest(doc_manager_.concat({doc_manager_.hard_line(), dangling})),
        doc_manager_.hard_line(),
        doc_manager_.text("}"),
    });
}

template <typename Group, typename Render>
auto formatter::with_cfg_group_comments(const Group&               group,
                                        usize                      end_line,
                                        const stdx::option<usize>& previous_end,
                                        Render&&                   render) -> syntax::doc_id {
    const auto start_line{ast_.location_of(*group.arms.front().predicate).line};
    const auto leading{consume_leading_comments(start_line, previous_end.has_value())};
    auto       doc{render()};
    const auto trailing{consume_trailing_comment(end_line)};
    if (trailing != doc_manager_.nil()) { doc = doc_manager_.concat({doc, trailing}); }
    if (leading != doc_manager_.nil()) {
        doc = doc_manager_.concat({leading, doc});
    } else if (previous_end && blank_line_within(*previous_end, start_line)) {
        doc = doc_manager_.concat({doc_manager_.hard_line(), doc});
    }
    return doc;
}

template <typename Group, typename ItemFmt, typename ItemStart, typename ItemEnd>
auto formatter::format_aggregate_cfg_group(const Group&         group,
                                           stdx::option<usize>& previous_end,
                                           ItemFmt&&            item_fmt,
                                           ItemStart&&          item_start,
                                           ItemEnd&&            item_end) -> syntax::doc_id {
    const auto& last{group.arms.back()};
    const auto  end_line{last.close ? last.close->line : item_end(last.items.back())};
    const auto  above{std::exchange(previous_end, end_line)};
    return with_cfg_group_comments(group, end_line, above, [&] {
        std::vector<syntax::doc_id> parts;
        for (usize a{0}; a < group.arms.size(); ++a) {
            const auto& arm{group.arms[a]};
            parts.emplace_back(cfg_arm_head(a == 0, arm.predicate));
            if (arm.items.empty()) {
                parts.emplace_back(empty_cfg_arm(arm.close));
                continue;
            }

            const auto& items{arm.items};
            auto        list{format_commented_items(
                items.size(),
                arm.close ? arm.close->line : item_end(items.back()),
                [&](usize i) { return item_start(items[i]); },
                [&](usize i) { return item_end(items[i]); },
                [&](usize i) { return item_fmt(items[i]); },
                true)};
            parts.emplace_back(commented_delimited("{", "}", std::move(list), true, true, false));
        }
        return doc_manager_.concat(std::move(parts));
    });
}

template <typename Group, typename ItemFmt, typename ItemStart, typename ItemEnd>
auto formatter::format_cfg_members(const Group&         group,
                                   stdx::option<usize>& previous_end,
                                   const ItemFmt&       item_fmt,
                                   const ItemStart&     item_start,
                                   const ItemEnd&       item_end) -> syntax::doc_id {
    const auto& last{group.arms.back()};
    const auto  end_line{last.close ? last.close->line : item_end(last.items.back())};
    const auto  above{std::exchange(previous_end, end_line)};
    return with_cfg_group_comments(group, end_line, above, [&] {
        std::vector<syntax::doc_id> parts;
        for (usize a{0}; a < group.arms.size(); ++a) {
            const auto& arm{group.arms[a]};
            parts.emplace_back(cfg_arm_head(a == 0, arm.predicate));

            std::vector<syntax::doc_id> items;
            bool                        has_comments{false};
            for (usize i{0}; i < arm.items.size(); ++i) {
                const auto& item{arm.items[i]};
                const auto  leading{consume_leading_comments(item_start(item), i != 0)};
                auto        item_doc{item_fmt(item)};
                const auto  trailing{consume_trailing_comment(item_end(item))};
                if (trailing != doc_manager_.nil()) {
                    item_doc = doc_manager_.concat({item_doc, trailing});
                }
                if (leading != doc_manager_.nil()) {
                    item_doc = doc_manager_.concat({leading, item_doc});
                } else if (i != 0 &&
                           blank_line_within(item_end(arm.items[i - 1]), item_start(item))) {
                    item_doc     = doc_manager_.concat({doc_manager_.hard_line(), item_doc});
                    has_comments = true;
                }
                has_comments |= leading != doc_manager_.nil() || trailing != doc_manager_.nil();
                items.emplace_back(item_doc);
            }
            if (items.empty()) {
                parts.emplace_back(empty_cfg_arm(arm.close));
                continue;
            }
            const auto dangling{arm.close
                                    ? consume_dangling_comments(arm.close->line, arm.close->column)
                                    : doc_manager_.nil()};
            if (dangling != doc_manager_.nil()) {
                items.emplace_back(dangling);
                has_comments = true;
            }

            const auto separator{has_comments ? doc_manager_.hard_line() : doc_manager_.line()};
            parts.emplace_back(doc_manager_.group(doc_manager_.concat({
                doc_manager_.text("{"),
                doc_manager_.nest(doc_manager_.concat(
                    {separator, doc_manager_.join(std::move(items), separator)})),
                separator,
                doc_manager_.text("}"),
            })));
        }
        return doc_manager_.concat(std::move(parts));
    });
}

auto formatter::format_member_cfg_group(const cfg_item_group<member_handle>& group,
                                        stdx::option<usize>& previous_end) -> syntax::doc_id {
    return format_cfg_members(
        group,
        previous_end,
        [&](const auto& item) { return format(item); },
        [&](const auto& item) { return ast_.location_of(item).line; },
        [&](const auto& item) { return ast_.end_location_of(item).line; });
}

auto formatter::format_members(std::vector<syntax::doc_id>&                      entries,
                               const member_list&                                members,
                               const std::vector<cfg_item_group<member_handle>>& cfg_groups,
                               gsl::span<const stmt_handle>                      tests) -> void {
    // A `test` block keeps its place among the members, by where it is written
    usize      next_test{0};
    const auto emit_tests_before{[&](stdx::option<usize> line) -> void {
        for (; next_test < tests.size(); ++next_test) {
            const auto test{tests[next_test]};
            const auto start{ast_.location_of(test).line};
            if (line && start >= *line) { return; }
            const bool after{!entries.empty()};
            const auto leading{consume_leading_comments(start, after)};
            auto       test_doc{format(test)};
            if (leading != doc_manager_.nil()) {
                test_doc = doc_manager_.concat({leading, test_doc});
            } else if (after) {
                test_doc = doc_manager_.concat({doc_manager_.hard_line(), test_doc});
            }
            entries.emplace_back(test_doc);
        }
    }};

    // A member after a `@cfg` group is set apart by a blank line, as one after a function is
    bool                after_cfg{false};
    stdx::option<usize> previous_end;
    const auto          flush_cfg{[&](usize position) -> void {
        for (const auto& group : cfg_groups) {
            if (group.position == position) {
                entries.emplace_back(format_member_cfg_group(group, previous_end));
                after_cfg = true;
            }
        }
    }};

    const auto member_start_line{[&](usize i) { return ast_.location_of(members[i]).line; }};
    const auto member_end_line{[&](usize i) { return ast_.end_location_of(members[i]).line; }};

    stdx::option<usize> region_end;
    flush_cfg(0);
    for (usize i{0}; i < members.size(); ++i) {
        if (auto region{take_verbatim_region(i,
                                             next_cfg_position(cfg_groups, members.size(), i),
                                             member_start_line,
                                             member_end_line,
                                             0,
                                             i != 0)}) {
            entries.emplace_back(region->doc);
            i += region->items - 1;
            region_end   = region->end_line;
            previous_end = region_end;
            flush_cfg(i + 1);
            continue;
        }

        emit_tests_before(member_start_line(i));
        const auto& member{members[i]};
        // i != 0 only: the field->first-member gap already gets a blank from aggregate_body.
        auto leading{consume_leading_comments(ast_.location_of(member).line, i != 0 && !after_cfg)};
        if (after_cfg && leading != doc_manager_.nil()) {
            leading = doc_manager_.concat({doc_manager_.hard_line(), leading});
        }
        auto       member_doc{format(member)};
        const auto next{i + 1 < members.size() ? stdx::opt_size{member_start_line(i + 1)}
                                               : stdx::none};
        const auto trailing{consume_own_trailing(member_end_line(i), next)};
        if (trailing != doc_manager_.nil()) {
            member_doc = doc_manager_.concat({member_doc, trailing});
        }
        if (leading != doc_manager_.nil()) {
            member_doc = doc_manager_.concat({leading, member_doc});
        } else if (after_cfg ||
                   (region_end ? member_start_line(i) > *region_end + 1
                               : i != 0 && blank_line_between(members[i - 1], members[i]))) {
            member_doc = doc_manager_.concat({doc_manager_.hard_line(), member_doc});
        }
        after_cfg    = false;
        region_end   = stdx::none;
        previous_end = member_end_line(i);
        entries.emplace_back(member_doc);
        flush_cfg(i + 1);
    }
    emit_tests_before(stdx::none);
}

template <typename Node, typename FieldItem, typename FieldEndLine>
auto formatter::format_field_aggregate(const Node&    node,
                                       usize          close_line,
                                       syntax::doc_id keyword,
                                       FieldItem&&    field_item,
                                       FieldEndLine&& field_end_line) -> syntax::doc_id {
    std::vector<syntax::doc_id> head;
    if (node.is_extern) { head.emplace_back(doc_manager_.text("extern ")); }
    if (node.is_packed) { head.emplace_back(doc_manager_.text("packed ")); }
    head.emplace_back(keyword);

    std::vector<syntax::doc_id> entries;
    stdx::option<usize>         previous_end; // the last line of the entry before
    const auto                  flush_cfg_groups{[&](usize position) -> void {
        for (const auto& group : node.cfg_groups) {
            if (group.position != position) { continue; }
            entries.emplace_back(format_aggregate_cfg_group(
                group,
                previous_end,
                field_item,
                [&](const auto& field) { return ast_.location_of(field.name).line; },
                field_end_line));
        }
    }};

    bool force_break{written(node.fields_force_break) ||
                     (!node.members.empty() || !node.tests.empty()) || !node.cfg_groups.empty()};

    const auto field_start_line{
        [&](usize i) { return ast_.location_of(node.fields[i].name).line; }};
    const auto field_end{[&](usize i) { return field_end_line(node.fields[i]); }};

    flush_cfg_groups(0);
    for (usize i{0}; i < node.fields.size(); ++i) {
        if (auto region{
                take_verbatim_region(i,
                                     next_cfg_position(node.cfg_groups, node.fields.size(), i),
                                     field_start_line,
                                     field_end,
                                     0,
                                     !entries.empty())}) {
            entries.emplace_back(region->doc);
            force_break  = true;
            previous_end = region->end_line;
            i += region->items - 1;
            flush_cfg_groups(i + 1);
            continue;
        }

        const auto& field{node.fields[i]};
        const auto  leading{
            consume_leading_comments(ast_.location_of(field.name).line, !entries.empty())};

        const auto more_follows{i + 1 < node.fields.size() ||
                                (!node.members.empty() || !node.tests.empty()) ||
                                !node.cfg_groups.empty()};
        auto       field_doc{field_item(field)};
        const auto next{i + 1 < node.fields.size() ? field_start_line(i + 1) : close_line};
        const auto trailing{consume_own_trailing(field_end_line(field), next)};
        if (more_follows || trailing != doc_manager_.nil()) {
            field_doc = doc_manager_.concat({field_doc, doc_manager_.text(",")});
        } else {
            field_doc = doc_manager_.concat(
                {field_doc, doc_manager_.if_break(doc_manager_.text(","), doc_manager_.nil())});
        }
        if (trailing != doc_manager_.nil()) {
            field_doc   = doc_manager_.concat({field_doc, trailing});
            force_break = true;
        }
        if (leading != doc_manager_.nil()) {
            field_doc   = doc_manager_.concat({leading, field_doc});
            force_break = true;
        } else if (previous_end && blank_line_within(*previous_end, field_start_line(i))) {
            field_doc   = doc_manager_.concat({doc_manager_.hard_line(), field_doc});
            force_break = true;
        }
        previous_end = field_end(i);
        entries.emplace_back(field_doc);
        flush_cfg_groups(i + 1);
    }

    const auto field_count{entries.size()};
    format_members(entries, node.members, node.member_cfg_groups, node.tests);

    head.emplace_back(aggregate_body(std::move(entries),
                                     field_count,
                                     {force_break, syntax::written_list{node.fields_force_break}}));
    return doc_manager_.concat(std::move(head));
}

auto formatter::format_struct(const struct_expr& node, usize close_line) -> syntax::doc_id {
    if (node.is_tuple()) {
        auto elements{format_commented_items(
            node.elements.size(),
            close_line,
            [&](usize i) { return ast_.location_of(node.elements[i]).line; },
            [&](usize i) { return ast_.end_location_of(node.elements[i]).line; },
            [&](usize i) {
                const bool spread{node.spreads_pack && i + 1 == node.elements.size()};
                return spread ? doc_manager_.concat(
                                    {format(node.elements[i]), doc_manager_.text("...")})
                              : format(node.elements[i]);
            })};
        return doc_manager_.concat(
            {keyword_doc(node.is_extern ? "extern struct" : "struct", node.region_params, " "),
             commented_delimited(
                 "{", "}", std::move(elements), true, true, written(node.fields_force_break))});
    }

    const auto keyword{
        node.backing_type
            ? doc_manager_.concat({keyword_doc("struct", node.region_params, "("),
                                   format(*node.backing_type),
                                   doc_manager_.text(") ")})
            : keyword_doc(node.is_opaque ? "opaque" : "struct", node.region_params, " ")};
    return format_field_aggregate(
        node,
        close_line,
        keyword,
        [&](const struct_expr::field& field) -> syntax::doc_id {
            std::vector<syntax::doc_id> parts;
            parts.emplace_back(with_attributes(
                field.attributes,
                doc_manager_.concat(
                    {doc_manager_.text(access_prefix(field.access())),
                     field.is_mutable ? doc_manager_.text("mut ") : doc_manager_.nil(),
                     format(field.name)})));
            parts.emplace_back(doc_manager_.text(": "));
            parts.emplace_back(format(field.explicit_type));
            if (field.default_value) {
                parts.emplace_back(doc_manager_.text(" = "));
                parts.emplace_back(format(*field.default_value));
            }
            return doc_manager_.concat(std::move(parts));
        },
        [&](const struct_expr::field& field) -> usize {
            if (field.default_value) { return ast_.end_location_of(*field.default_value).line; }
            return ast_.end_location_of(field.explicit_type).line;
        });
}

auto formatter::format_union(const union_expr& node, usize close_line) -> syntax::doc_id {
    const bool inferred{node.tag == union_expr::tag_kind::INFERRED};
    auto       keyword{keyword_doc("union", node.region_params, inferred ? "(enum) " : " ")};
    if (!inferred && (node.tag_type || node.backing_type)) {
        keyword = doc_manager_.concat({keyword_doc("union", node.region_params, "("),
                                       format(node.tag_type ? *node.tag_type : *node.backing_type),
                                       doc_manager_.text(") ")});
    }
    return format_field_aggregate(
        node,
        close_line,
        keyword,
        [&](const union_expr::field& field) -> syntax::doc_id {
            return doc_manager_.concat({with_attributes(field.attributes, format(field.name)),
                                        doc_manager_.text(": "),
                                        format(field.explicit_type)});
        },
        [&](const union_expr::field& field) -> usize {
            return ast_.end_location_of(field.explicit_type).line;
        });
}

auto formatter::format_enum(const enum_expr& node, usize close_line) -> syntax::doc_id {
    std::vector<syntax::doc_id> head;
    head.emplace_back(doc_manager_.text("enum "));

    const auto variant_item{[&](const enum_expr::enumeration& variant) -> syntax::doc_id {
        return variant.value
                   ? doc_manager_.concat(
                         {format(variant.name), doc_manager_.text(" = "), format(*variant.value)})
                   : format(variant.name);
    }};

    std::vector<syntax::doc_id> entries;
    stdx::option<usize>         previous_end; // the last line of the entry before
    const auto                  flush_cfg_groups{[&](usize position) -> void {
        for (const auto& group : node.cfg_groups) {
            if (group.position == position) {
                entries.emplace_back(format_aggregate_cfg_group(
                    group,
                    previous_end,
                    variant_item,
                    [&](const auto& variant) { return ast_.location_of(variant.name).line; },
                    [&](const auto& variant) {
                        return variant.value ? ast_.end_location_of(*variant.value).line
                                             : ast_.end_location_of(variant.name).line;
                    }));
            }
        }
    }};

    bool force_break{written(node.enumerations_force_break) ||
                     (!node.members.empty() || !node.tests.empty()) || !node.cfg_groups.empty()};

    const auto& variants{node.enumerations};
    const auto variant_start_line{[&](usize i) { return ast_.location_of(variants[i].name).line; }};
    const auto variant_end_line{[&](usize i) {
        return variants[i].value ? ast_.end_location_of(*variants[i].value).line
                                 : ast_.end_location_of(variants[i].name).line;
    }};

    const auto total_enums{node.enumerations.size() + (node.non_exhaustive ? 1 : 0)};
    flush_cfg_groups(0);
    for (usize i{0}; i < node.enumerations.size(); ++i) {
        if (auto region{take_verbatim_region(i,
                                             next_cfg_position(node.cfg_groups, variants.size(), i),
                                             variant_start_line,
                                             variant_end_line,
                                             0,
                                             !entries.empty())}) {
            entries.emplace_back(region->doc);
            force_break  = true;
            previous_end = region->end_line;
            i += region->items - 1;
            flush_cfg_groups(i + 1);
            continue;
        }

        const auto& enumeration{node.enumerations[i]};
        const auto& start_loc{ast_.location_of(enumeration.name)};
        const auto  leading{consume_leading_comments(start_loc.line, !entries.empty())};

        auto       enum_doc{variant_item(enumeration)};
        const auto end_line{variant_end_line(i)};
        const auto more_follows{i + 1 < total_enums ||
                                (!node.members.empty() || !node.tests.empty()) ||
                                !node.cfg_groups.empty()};
        const auto next{i + 1 < variants.size() ? variant_start_line(i + 1) : close_line};
        const auto trailing{consume_own_trailing(end_line, next)};
        if (more_follows || trailing != doc_manager_.nil()) {
            enum_doc = doc_manager_.concat({enum_doc, doc_manager_.text(",")});
        } else {
            enum_doc = doc_manager_.concat(
                {enum_doc, doc_manager_.if_break(doc_manager_.text(","), doc_manager_.nil())});
        }
        if (trailing != doc_manager_.nil()) {
            enum_doc    = doc_manager_.concat({enum_doc, trailing});
            force_break = true;
        }
        if (leading != doc_manager_.nil()) {
            enum_doc    = doc_manager_.concat({leading, enum_doc});
            force_break = true;
        } else if (previous_end && blank_line_within(*previous_end, start_loc.line)) {
            enum_doc    = doc_manager_.concat({doc_manager_.hard_line(), enum_doc});
            force_break = true;
        }
        previous_end = end_line;
        entries.emplace_back(enum_doc);
        flush_cfg_groups(i + 1);
    }
    if (node.non_exhaustive) {
        const auto leading{consume_leading_comments(node.wildcard_line, !entries.empty())};
        auto       non_ex{doc_manager_.text("_")};
        if ((!node.members.empty() || !node.tests.empty())) {
            non_ex = doc_manager_.concat({non_ex, doc_manager_.text(",")});
        } else {
            non_ex = doc_manager_.concat(
                {non_ex, doc_manager_.if_break(doc_manager_.text(","), doc_manager_.nil())});
        }
        if (leading != doc_manager_.nil()) {
            non_ex      = doc_manager_.concat({leading, non_ex});
            force_break = true;
        } else if (previous_end && blank_line_within(*previous_end, node.wildcard_line)) {
            non_ex      = doc_manager_.concat({doc_manager_.hard_line(), non_ex});
            force_break = true;
        }
        entries.emplace_back(non_ex);
    }
    const auto value_count{entries.size()};
    format_members(entries, node.members, node.member_cfg_groups, node.tests);

    if (node.underlying) {
        head.emplace_back(doc_manager_.text(": "));
        head.emplace_back(format(*node.underlying));
        head.emplace_back(doc_manager_.text(" "));
    }
    head.emplace_back(
        aggregate_body(std::move(entries),
                       value_count,
                       {force_break, syntax::written_list{node.enumerations_force_break}}));
    return doc_manager_.concat(std::move(head));
}

auto formatter::format_interface(const interface_expr& node, usize close_line) -> syntax::doc_id {
    std::vector<syntax::doc_id> entries;
    bool                        commented{false};
    bool                        after_cfg{false};
    usize                       previous_end{0};

    // Where a member is written, and what formats it once its leading comments are consumed
    struct entry {
        ast::node_id                    name;
        usize                           start;
        usize                           end;
        std::function<syntax::doc_id()> make;
    };

    // `make` must run between the leading- and trailing-comment consumption: formatting a
    // default-method body advances the shared comment cursor past interior comments, so a body
    // built before `consume_leading_comments` would swallow this member's own leading comment.
    const auto add_member{[&](const entry& member, bool starts_group) {
        const auto     leading{consume_leading_comments(member.start, !starts_group)};
        syntax::doc_id body{member.make()};
        // A comment on the closing brace's line follows the brace, not this member
        const auto trailing{member.end < close_line ? consume_trailing_comment(member.end)
                                                    : doc_manager_.nil()};
        if (trailing != doc_manager_.nil()) { body = doc_manager_.concat({body, trailing}); }
        if (leading != doc_manager_.nil()) { body = doc_manager_.concat({leading, body}); }
        commented |= leading != doc_manager_.nil() || trailing != doc_manager_.nil();
        if ((starts_group || after_cfg) && !entries.empty()) {
            body = doc_manager_.concat({doc_manager_.hard_line(), body});
        } else if (!starts_group && leading == doc_manager_.nil() &&
                   blank_line_within(previous_end, member.start)) {
            body      = doc_manager_.concat({doc_manager_.hard_line(), body});
            commented = true;
        }
        after_cfg    = false;
        previous_end = member.end;
        entries.emplace_back(body);
    }};

    std::vector<entry> types;
    types.reserve(node.assoc_types.size());
    for (const auto& at : node.assoc_types) {
        types.emplace_back<entry>({
            .name  = at.name,
            .start = ast_.location_of(at.name).line,
            .end   = ast_.end_location_of(at.default_type.value_or(at.annotation)).line,
            .make =
                [this, &at] {
                    std::vector<syntax::doc_id> parts{
                        format(at.name), doc_manager_.text(": "), format(at.annotation)};
                    if (at.default_type) {
                        parts.emplace_back(doc_manager_.text(" = "));
                        parts.emplace_back(format(*at.default_type));
                    }
                    parts.emplace_back(doc_manager_.text(";"));
                    return with_attributes(at.attributes, doc_manager_.concat(std::move(parts)));
                },
        });
    }

    std::vector<entry> consts;
    consts.reserve(node.assoc_consts.size());
    for (const auto& ac : node.assoc_consts) {
        consts.emplace_back<entry>({
            .name  = ac.name,
            .start = ast_.location_of(ac.name).line,
            .end   = ac.default_value ? ast_.end_location_of(*ac.default_value).line
                                      : ast_.end_location_of(ac.explicit_type).line,
            .make =
                [this, &ac] {
                    std::vector<syntax::doc_id> parts{doc_manager_.text("const "),
                                                      format(ac.name),
                                                      doc_manager_.text(": "),
                                                      format(ac.explicit_type)};
                    if (ac.default_value) {
                        parts.emplace_back(doc_manager_.text(" = "));
                        parts.emplace_back(format_before_semicolon(
                            *ac.default_value, [&] { return format(*ac.default_value); }));
                    }
                    parts.emplace_back(doc_manager_.text(";"));
                    return with_attributes(ac.attributes, doc_manager_.concat(std::move(parts)));
                },
        });
    }

    std::vector<entry> methods;
    methods.reserve(node.methods.size());
    for (const auto& m : node.methods) {
        methods.emplace_back<entry>({
            .name  = m.name,
            .start = ast_.location_of(m.name).line,
            .end   = ast_.end_location_of(*m.signature).line,
            .make =
                [this, &m] {
                    std::vector<syntax::doc_id> parts;
                    parts.emplace_back(with_attributes(
                        m.attributes,
                        doc_manager_.concat({doc_manager_.text(access_prefix(m.access())),
                                             doc_manager_.text("const "),
                                             format(m.name)})));
                    parts.emplace_back(doc_manager_.text(" = "));
                    parts.emplace_back(format(*m.signature));
                    parts.emplace_back(doc_manager_.text(";"));
                    return doc_manager_.concat(std::move(parts));
                },
        });
    }

    // A member of a `@cfg` arm is written in its group, which stands among the methods
    ankerl::unordered_dense::map<usize, gsl::not_null<const entry*>> by_name;
    for (const auto* list : {&types, &consts, &methods}) {
        for (const auto& member : *list) { by_name.emplace(member.name.get_index(), &member); }
    }
    ankerl::unordered_dense::set<usize> gated;
    for (const auto& group : node.cfg_groups) {
        for (const auto& arm : group.arms) {
            for (const auto name : arm.items) { gated.insert(ast::node_id{name}.get_index()); }
        }
    }
    const auto add_groups{[&](usize position, bool starts_group) {
        for (const auto& group : node.cfg_groups) {
            if (group.position != position) { continue; }
            const auto at{[&](identifier_handle name) -> const entry& {
                return *by_name.at(ast::node_id{name}.get_index());
            }};
            auto above{entries.empty() ? stdx::option<usize>{} : stdx::option<usize>{previous_end}};
            auto doc{format_cfg_members(
                group,
                above,
                [&](const auto& name) { return at(name).make(); },
                [&](const auto& name) { return at(name).start; },
                [&](const auto& name) { return at(name).end; })};
            if (starts_group && !entries.empty() &&
                !blank_line_within(previous_end,
                                   ast_.location_of(*group.arms.front().predicate).line)) {
                doc = doc_manager_.concat({doc_manager_.hard_line(), doc});
            }
            entries.emplace_back(doc);
            previous_end = *above;
            commented    = true;
            after_cfg    = true;
            starts_group = false;
        }
        return starts_group;
    }};

    for (const auto* list : {&types, &consts}) {
        bool starts_group{true};
        for (const auto& member : *list) {
            if (gated.contains(member.name.get_index())) { continue; }
            add_member(member, std::exchange(starts_group, false));
        }
    }
    bool starts_group{true};
    for (usize i{0}; i < methods.size(); ++i) {
        starts_group = add_groups(i, starts_group);
        if (gated.contains(methods[i].name.get_index())) { continue; }
        add_member(methods[i], std::exchange(starts_group, false));
    }
    DISCARD(add_groups(methods.size(), starts_group));

    std::vector<syntax::doc_id> head{doc_manager_.text("interface ")};
    if (!node.requirements.empty()) {
        std::vector<syntax::doc_id> required;
        required.reserve(node.requirements.size());
        for (const auto requirement : node.requirements) {
            required.emplace_back(format(requirement));
        }
        head.emplace_back(doc_manager_.text(": "));
        head.emplace_back(doc_manager_.join(std::move(required), doc_manager_.text(" + ")));
        head.emplace_back(doc_manager_.text(" "));
    }
    head.emplace_back(aggregate_body(std::move(entries), 0, commented));
    return doc_manager_.concat(std::move(head));
}

auto formatter::aggregate_body(std::vector<syntax::doc_id> entries,
                               usize                       comma_count,
                               list_break                  force_break) -> syntax::doc_id {
    if (entries.empty()) { return doc_manager_.text("{}"); }

    std::vector<syntax::doc_id> body;
    for (usize i{0}; i < entries.size(); ++i) {
        if (i != 0) {
            body.emplace_back(doc_manager_.line());
            if (i == comma_count) { body.emplace_back(doc_manager_.hard_line()); }
        }
        body.emplace_back(entries[i]);
    }

    return doc_manager_.group(doc_manager_.concat({
                                  doc_manager_.text("{"),
                                  doc_manager_.nest(doc_manager_.concat(
                                      {doc_manager_.line(), doc_manager_.concat(std::move(body))})),
                                  doc_manager_.line(),
                                  doc_manager_.text("}"),
                              }),
                              force_break,
                              false,
                              force_break.list);
}

auto formatter::attribute_list_doc(const attribute_list& list) -> syntax::doc_id {
    std::vector<syntax::doc_id> items;
    items.reserve(list.items.size());
    for (const auto& item : list.items) {
        const auto name{doc_manager_.text(attribute_spec_of(item.kind).name)};
        if (item.args.empty()) {
            items.emplace_back(name);
            continue;
        }
        std::vector<syntax::doc_id> args;
        args.reserve(item.args.size());
        for (const auto arg : item.args) { args.emplace_back(format(arg)); }
        items.emplace_back(
            doc_manager_.concat({name,
                                 doc_manager_.text("("),
                                 doc_manager_.join(std::move(args), doc_manager_.text(", ")),
                                 doc_manager_.text(")")}));
    }
    return doc_manager_.concat({doc_manager_.text("@["),
                                doc_manager_.join(std::move(items), doc_manager_.text(", ")),
                                doc_manager_.text(list.force_break ? ",]" : "]")});
}

auto formatter::with_attributes(const stdx::option<attribute_list>& attributes, syntax::doc_id head)
    -> syntax::doc_id {
    if (!attributes) { return head; }
    const auto separator{attributes->force_break ? doc_manager_.hard_line() : doc_manager_.line()};
    return doc_manager_.prefix_group(
        doc_manager_.concat({attribute_list_doc(*attributes), separator, head}),
        attributes->force_break);
}

auto formatter::decl_prefix(const decl_stmt& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> parts;
    if (const auto prefix{access_prefix(node.access())}; !prefix.empty()) {
        parts.emplace_back(doc_manager_.text(prefix));
    }
    if (node.has_modifier(decl_modifiers::EXPORT)) {
        if (node.link_name) {
            parts.emplace_back(doc_manager_.concat(
                {doc_manager_.text("export("), format(*node.link_name), doc_manager_.text(") ")}));
        } else {
            parts.emplace_back(doc_manager_.text("export "));
        }
    }
    if (node.has_modifier(decl_modifiers::EXTERN)) {
        if (node.extern_target && node.link_name) {
            parts.emplace_back(doc_manager_.concat({doc_manager_.text("extern("),
                                                    format(*node.extern_target),
                                                    doc_manager_.text(", "),
                                                    format(*node.link_name),
                                                    doc_manager_.text(") ")}));
        } else if (node.extern_target) {
            parts.emplace_back(doc_manager_.concat({doc_manager_.text("extern("),
                                                    format(*node.extern_target),
                                                    doc_manager_.text(") ")}));
        } else {
            parts.emplace_back(doc_manager_.text("extern "));
        }
    }
    if (node.has_modifier(decl_modifiers::WEAK)) { parts.emplace_back(doc_manager_.text("weak ")); }
    if (node.has_modifier(decl_modifiers::THREADLOCAL)) {
        parts.emplace_back(doc_manager_.text("threadlocal "));
    }
    const bool is_mut{node.has_modifier(decl_modifiers::MUT)};
    if (node.has_modifier(decl_modifiers::COMPTIME)) {
        parts.emplace_back(doc_manager_.text(is_mut ? "comptime let mut " : "const "));
    } else if (is_mut) {
        parts.emplace_back(doc_manager_.text("let mut "));
    } else if (node.has_modifier(decl_modifiers::LET)) {
        parts.emplace_back(doc_manager_.text("let "));
    }
    return doc_manager_.concat(std::move(parts));
}

auto formatter::is_assignment(node_id stmt) const -> bool {
    const auto expr{ast_.get_as_opt<expr_stmt>(stmt)};
    return expr && node_id{expr->expression}.get_kind() == node_kind::ASSIGNMENT_EXPRESSION;
}

auto formatter::moved_body(stdx::option<node_id> owner, node_id stmt) -> syntax::doc_id {
    const auto body{tail_clause(owner, stmt)};
    // An assignment split around its `=` hides where the body starts, so it always moves first
    if (is_assignment(stmt) && !doc_manager_.contains_hard_break(body)) {
        return doc_manager_.group(
            doc_manager_.nest(doc_manager_.concat({doc_manager_.line(), body})));
    }
    return doc_manager_.assigned(body, true);
}

auto formatter::tail_clause(stdx::option<node_id> owner, node_id stmt) -> syntax::doc_id {
    // Expression bodies omit `;` unless needed to delimit trailing tokens (e.g. `...1; and b`)
    if (const auto expr{ast_.get_as_opt<expr_stmt>(stmt)}) {
        // A label's body is a statement, which the `;` ends too: `f(blk: while (c) {} else 0;)`
        if (owner && semicolon_after_ != ast_.end_location_of(*owner) &&
            ((continues_after_semicolon(*expr) && closed_after_ != ast_.end_location_of(*owner)) ||
             (expr->terminated && label_body_ && label_body_->get_kind() == owner->get_kind() &&
              label_body_->get_index() == owner->get_index()))) {
            return format(stmt);
        }
        return chained(format(expr->expression));
    }

    // Jumps keep their own end outside statements (like in types), and match arms skip it
    if (owner && semicolon_after_ != ast_.end_location_of(*owner)) { return format(stmt); }
    if (const auto ret{ast_.get_as_opt<return_stmt>(stmt)}) {
        return doc_manager_.concat({
            doc_manager_.text("return"),
            ret->expression
                ? doc_manager_.concat({doc_manager_.text(" "), chained(format(*ret->expression))})
                : doc_manager_.nil(),
        });
    }

    if (const auto yielded{ast_.get_as_opt<yield_stmt>(stmt)}) {
        return doc_manager_.concat({doc_manager_.text("yield "), format(yielded->value)});
    }

    if (const auto brk{ast_.get_as_opt<break_stmt>(stmt)}) {
        return doc_manager_.concat({
            doc_manager_.text("break"),
            brk->label ? doc_manager_.concat({doc_manager_.text(" :"), format(*brk->label)})
                       : doc_manager_.nil(),
            brk->expression
                ? doc_manager_.concat({doc_manager_.text(" "), format(*brk->expression)})
                : doc_manager_.nil(),
        });
    }

    if (const auto cont{ast_.get_as_opt<continue_stmt>(stmt)}) {
        return doc_manager_.concat({
            doc_manager_.text("continue"),
            cont->label ? doc_manager_.concat({doc_manager_.text(" :"), format(*cont->label)})
                        : doc_manager_.nil(),
        });
    }
    return format(stmt);
}

auto formatter::visit(node_id id, const array_expr& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> head;
    head.emplace_back(doc_manager_.text("["));
    if (node.size) {
        head.emplace_back(format(*node.size));
    } else if (!node.is_type_expr) {
        head.emplace_back(doc_manager_.text("_"));
    }
    if (node.null_terminated) { head.emplace_back(doc_manager_.text(":0")); }
    head.emplace_back(doc_manager_.text("]"));
    if (node.mut_elements) { head.emplace_back(doc_manager_.text("mut ")); }
    if (node.poly_elements) { head.emplace_back(doc_manager_.text("mut? ")); }
    head.emplace_back(format(node.item_explicit_type));
    if (node.is_type_expr) { return doc_manager_.concat(std::move(head)); }

    auto items{format_commented_items(
        node.items.size(),
        ast_.end_location_of(id).line,
        [&](usize i) { return first_line(node_id{node.items[i]}); },
        [&](usize i) { return ast_.end_location_of(node.items[i]).line; },
        [&](usize i) { return format(node.items[i]); })};
    head.emplace_back(commented_delimited(
        "{", "}", std::move(items), true, true, written(node.items_force_break)));

    return doc_manager_.concat(std::move(head));
}

auto formatter::visit(node_id, const asm_expr& node) -> syntax::doc_id {
    const auto operand_doc = [&](const asm_expr::operand& op) -> syntax::doc_id {
        return doc_manager_.concat({
            format(op.constraint),
            doc_manager_.text(" = "),
            op.value ? format(*op.value) : doc_manager_.text("_"),
        });
    };
    const auto operand_list = [&](std::string_view                      label,
                                  const std::vector<asm_expr::operand>& ops) -> syntax::doc_id {
        std::vector<syntax::doc_id> items;
        items.reserve(ops.size());
        for (const auto& op : ops) { items.emplace_back(operand_doc(op)); }
        return doc_manager_.concat({
            doc_manager_.text(label),
            doc_manager_.text(": "),
            doc_manager_.delimited(
                "(", ")", std::move(items), false, false, written(node.operands_force_break)),
        });
    };

    std::vector<syntax::doc_id> clauses;
    // A multiline template starts on its own line, and the `,` after it on the next
    if (node.tmpl->get_token_type() == syntax::token_type_t::MULTILINE_STRING) {
        clauses.emplace_back(doc_manager_.concat({
            doc_manager_.text("template:"),
            doc_manager_.nest(
                doc_manager_.concat({doc_manager_.hard_line(),
                                     doc_manager_.without_trailing_hard_line(format(node.tmpl))})),
            doc_manager_.hard_line(),
        }));
    } else {
        clauses.emplace_back(doc_manager_.concat({
            doc_manager_.text("template: "),
            format(node.tmpl),
        }));
    }
    if (!node.outputs.empty()) { clauses.emplace_back(operand_list("outputs", node.outputs)); }
    if (!node.inputs.empty()) { clauses.emplace_back(operand_list("inputs", node.inputs)); }
    if (!node.clobbers.empty()) {
        std::vector<syntax::doc_id> items;
        items.reserve(node.clobbers.size());
        for (const auto& clobber : node.clobbers) { items.emplace_back(format(clobber)); }
        clauses.emplace_back(doc_manager_.concat({
            doc_manager_.text("clobbers: "),
            doc_manager_.delimited(
                "(", ")", std::move(items), false, false, written(node.operands_force_break)),
        }));
    }
    if (!node.options.empty()) {
        std::vector<syntax::doc_id> items;
        items.reserve(node.options.size());
        for (const auto opt : node.options) {
            items.emplace_back(doc_manager_.text(asm_option_spelling(opt)));
        }
        clauses.emplace_back(doc_manager_.concat({
            doc_manager_.text("options: "),
            doc_manager_.delimited(
                "(", ")", std::move(items), false, false, written(node.operands_force_break)),
        }));
    }

    std::vector<syntax::doc_id> head;
    head.emplace_back(doc_manager_.text("asm "));
    if (node.result_type) {
        head.emplace_back(format(*node.result_type));
        head.emplace_back(doc_manager_.text(" "));
    }
    head.emplace_back(doc_manager_.delimited("{", "}", std::move(clauses), true, true));
    return doc_manager_.concat(std::move(head));
}

auto formatter::ends_with_aggregate(expr_handle expr) const -> bool {
    switch (expr.get_kind()) {
    case node_kind::INITIALIZER_EXPRESSION:
    case node_kind::WITH_EXPRESSION:        return true;
    case node_kind::ARRAY_EXPRESSION: return !ast_.get_as<array_expr>(node_id{expr}).is_type_expr;
    case node_kind::BINARY_EXPRESSION:
        return ends_with_aggregate(ast_.get_as<binary_expr>(node_id{expr}).rhs);
    default: return false;
    }
}

auto formatter::opens_bracket(expr_handle expr) const -> bool {
    switch (expr.get_kind()) {
    case node_kind::CALL_EXPRESSION:
    case node_kind::INITIALIZER_EXPRESSION:
    case node_kind::MATCH_EXPRESSION:
    case node_kind::FUNCTION_EXPRESSION:    return true;
    case node_kind::ARRAY_EXPRESSION: return !ast_.get_as<array_expr>(node_id{expr}).is_type_expr;
    case node_kind::BINARY_EXPRESSION:
        return opens_bracket(ast_.get_as<binary_expr>(node_id{expr}).lhs);
    case node_kind::DOT_EXPRESSION:
        return opens_bracket(ast_.get_as<dot_expr>(node_id{expr}).object);
    default: return false;
    }
}

auto formatter::visit(node_id id, const call_expr& node) -> syntax::doc_id {
    // `@call(modifier, f, args...)`: the modifier and the callee lead the argument list
    const usize lead{node.modifier ? 2UZ : 0UZ};
    const auto callee{node.modifier ? doc_manager_.text("@call") : operand(node_id{node.function})};

    const auto arg_line{[&](usize i, bool end) -> usize {
        if (i < lead) {
            const node_id lead_id{i == 0 ? node_id{*node.modifier} : node.function};
            return end ? ast_.end_location_of(lead_id).line : ast_.location_of(lead_id).line;
        }
        return node.arguments[i - lead].visit(
            [&](expr_handle h) {
                return end ? ast_.end_location_of(h).line : first_line(node_id{h});
            },
            [&](auto h) { return end ? ast_.end_location_of(h).line : ast_.location_of(h).line; });
    }};
    const auto render_arg{[&](usize i) -> syntax::doc_id {
        if (i < lead) { return i == 0 ? format(*node.modifier) : format(node.function); }
        const auto idx{i - lead};
        auto       rendered{node.arguments[idx].visit([&](auto h) { return format(h); })};
        // A lone argument stays against its parentheses
        if (node.arguments.size() > 1) { rendered = chained(rendered); }
        // `f(rest...)`: this argument was written with a trailing pack-expansion `...`.
        if (idx < node.pack_expansions.size() && node.pack_expansions[idx]) {
            rendered = doc_manager_.concat({rendered, doc_manager_.text("...")});
        }
        return rendered;
    }};

    auto           args{format_commented_items(
        lead + node.arguments.size(),
        ast_.end_location_of(id).line,
        [&](usize i) { return arg_line(i, false); },
        [&](usize i) { return arg_line(i, true); },
        render_arg)};
    const auto     lone{lead == 0 && node.arguments.size() == 1 && !written(node.args_force_break)
                            ? node.arguments.front().as_opt<expr_handle>()
                            : stdx::none};
    const auto     last{lead + node.arguments.size() > 1 && !written(node.args_force_break)
                            ? node.arguments.back().as_opt<expr_handle>()
                            : stdx::none};
    const call_hug hug{
        .lone_aggregate = lone && ends_with_aggregate(*lone),
        .lone_bracket   = lone && opens_bracket(*lone),
        .last_aggregate = last && ends_with_aggregate(*last),
    };
    const auto breaks{written(node.args_force_break)};
    auto       chain{chain_of(callee)};
    const auto member{ast_.get_as_opt<dot_expr>(node_id{node.function})};
    if (!member || chain.tail == doc_manager_.nil()) {
        return call_arguments(callee, std::move(args), hug, true, breaks);
    }

    const auto link{call_arguments(chain.tail, args, hug, true, breaks)};
    chain.tail = doc_manager_.nil();
    const bool commented{std::exchange(chain.tail_commented, false)};
    if (chain.links.empty() && !commented && joins_head(*member)) {
        chain.head = doc_manager_.concat({chain.head, link});
    } else {
        chain.links.emplace_back(link);
    }
    return keep_chain(std::move(chain), call_arguments(callee, std::move(args), hug, true, breaks));
}

auto formatter::chain_of(syntax::doc_id doc) const -> call_chain {
    const auto found{chains_.find(doc)};
    if (found != chains_.end()) { return found->second; }
    return {.head = doc, .links = {}, .tail = doc_manager_.nil()};
}

auto formatter::keep_chain(call_chain chain, syntax::doc_id plain) -> syntax::doc_id {
    auto doc{plain};
    if (chain.commented) {
        std::vector<syntax::doc_id> under;
        for (const auto link : chain.links) {
            under.emplace_back(doc_manager_.hard_line());
            under.emplace_back(link);
        }
        // What isn't called yet goes on the last line, unless a comment ends that
        if (chain.tail_commented) { under.emplace_back(doc_manager_.hard_line()); }
        under.emplace_back(chain.tail);
        doc = doc_manager_.concat(
            {chain.head, doc_manager_.nest(doc_manager_.concat(std::move(under)))});
    }
    chains_.insert_or_assign(doc, std::move(chain));
    return doc;
}

auto formatter::with_suffix(syntax::doc_id plain, syntax::doc_id object, syntax::doc_id suffix)
    -> syntax::doc_id {
    auto  chain{chain_of(object)};
    auto& last{chain.tail != doc_manager_.nil() ? chain.tail
               : chain.links.empty()            ? chain.head
                                                : chain.links.back()};
    last = doc_manager_.concat({last, suffix});
    return keep_chain(std::move(chain), plain);
}

auto formatter::joins_head(const dot_expr& callee) -> bool {
    const auto name_of{[&](node_id id) -> std::string_view {
        if (const auto name{ast_.get_as_opt<identifier_expr>(id)}) { return name->name; }
        if (const auto dot{ast_.get_as_opt<dot_expr>(id)}) {
            return ast_.get_as<identifier_expr>(dot->member).name;
        }
        return {};
    }};
    const auto names_type{[](std::string_view name) {
        return !name.empty() && name.front() >= 'A' && name.front() <= 'Z' &&
               std::ranges::any_of(name, [](char c) { return c >= 'a' && c <= 'z'; });
    }};
    // `Box(u8).new(a)` and `std.Box(u8)` name a type or make one
    const node_id object{callee.object};
    if (names_type(ast_.get_as<identifier_expr>(callee.member).name) ||
        names_type(name_of(object))) {
        return true;
    }
    if (const auto call{ast_.get_as_opt<call_expr>(object)}) {
        const node_id made{call->function};
        return made.get_builtin().has_value() || names_type(name_of(made));
    }

    // A name no longer than an indent leaves nothing for the calls to line up under
    if (const auto name{ast_.get_as_opt<identifier_expr>(object)};
        name && name->name.size() <= indent_spaces_) {
        return true;
    }

    // A function of a module, as `std.mem.find` is
    auto at{object};
    while (const auto dot{ast_.get_as_opt<dot_expr>(at)}) {
        const auto name{name_of(at)};
        if (name.empty() || name.front() < 'a' || name.front() > 'z') { return false; }
        at = node_id{dot->object};
    }
    const auto root{ast_.get_as_opt<identifier_expr>(at)};
    if (!root) { return false; }
    if (!imported_) {
        imported_.emplace();
        for (const auto id : ast_.nodes_of<import_stmt>()) {
            if (const auto named{ast_.get_as<import_stmt>(id).get_name(ast_)}) {
                imported_->insert(named->second);
            }
        }
    }
    return imported_->contains(root->name);
}

auto formatter::chained(syntax::doc_id doc) -> syntax::doc_id {
    const auto found{chains_.find(doc)};
    if (found == chains_.end() || found->second.commented || found->second.links.size() < 2) {
        return doc;
    }
    auto chain{found->second};
    chain.links.back() = doc_manager_.concat({chain.links.back(), chain.tail});
    return doc_manager_.chain(doc, chain.head, std::move(chain.links));
}

auto formatter::call_arguments(syntax::doc_id  callee,
                               commented_items args,
                               call_hug        hug,
                               bool            trailing_comma,
                               list_break      force_break) -> syntax::doc_id {
    // A lone argument ending in an aggregate literal or that always breaks hugs the parentheses
    const bool lone_item{args.items.size() == 1 && !args.has_comments};
    const auto hugged{
        lone_item ? doc_manager_.concat(
                        {callee, doc_manager_.text("("), args.items[0], doc_manager_.text(")")})
                  : doc_manager_.nil()};
    if (lone_item && (hug.lone_aggregate || doc_manager_.contains_hard_break(args.items[0]))) {
        return hugged;
    }

    // `f(a, b, .{` keeps the leading arguments on the call's line when they fit there flat
    stdx::option<std::pair<syntax::doc_id, syntax::doc_id>> last_hug;
    if (hug.last_aggregate && args.items.size() > 1 && !args.has_comments && !force_break &&
        std::ranges::none_of(
            args.items | std::views::take(args.items.size() - 1),
            [&](syntax::doc_id item) { return doc_manager_.contains_hard_break(item); })) {
        std::vector<syntax::doc_id> head{callee, doc_manager_.text("(")};
        for (usize i{0}; i + 1 < args.items.size(); ++i) {
            head.emplace_back(args.items[i]);
            head.emplace_back(doc_manager_.text(", "));
        }
        last_hug.emplace(doc_manager_.concat(std::move(head)),
                         doc_manager_.concat({args.items.back(), doc_manager_.text(")")}));
    }

    // An argument that always breaks breaks the list, as it will once a trailing comma is added
    const list_break breaks{force_break || any_item_breaks(args), force_break.list};

    // One that opens with a bracket hugs when its first line fits
    const auto expanded{doc_manager_.concat({
        callee,
        commented_delimited("(", ")", std::move(args), false, trailing_comma, breaks),
    })};
    if (last_hug) { return doc_manager_.hug(last_hug->first, last_hug->second, expanded); }
    if (lone_item && hug.lone_bracket) { return doc_manager_.hug(hugged, expanded); }
    return expanded;
}

auto formatter::visit(node_id, const do_while_loop_expr& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text(node.is_unrolled ? "unroll do " : "do "),
        format(node.block),
        doc_manager_.text(" while ("),
        format(node.condition),
        doc_manager_.text(")"),
    });
}

auto formatter::visit(node_id id, const enum_expr& node) -> syntax::doc_id {
    return format_enum(node, ast_.end_location_of(id).line);
}

auto formatter::format_capture(const capture_t& capture, bool trailing_space) -> syntax::doc_id {
    if (capture.pattern) {
        return doc_manager_.concat({
            doc_manager_.text("|"),
            format(*capture.pattern),
            doc_manager_.text(trailing_space ? "| " : "|"),
        });
    }
    return doc_manager_.concat({
        doc_manager_.text(capture.is_mut ? "|mut " : "|"),
        doc_manager_.text(modifier_prefix(capture.modifier)),
        format(capture.payload),
        doc_manager_.text(trailing_space ? "| " : "|"),
    });
}

auto formatter::visit(node_id, const capture_pattern_expr& node) -> syntax::doc_id {
    return node.is_bare_discard ? doc_manager_.text("_") : format_capture(node.capture);
}

auto formatter::visit(node_id, const bound_pattern_expr& node) -> syntax::doc_id {
    return doc_manager_.concat(
        {format(node.pattern), doc_manager_.text(" "), format_capture(node.capture)});
}

auto formatter::visit(node_id id, const for_loop_expr& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> iterables;
    iterables.reserve(node.iterables.size());
    for (const auto& it : node.iterables) { iterables.emplace_back(format(it)); }

    std::vector<syntax::doc_id> captures;
    captures.reserve(node.captures.size());
    for (const auto& capture : node.captures) {
        captures.emplace_back(
            capture.pattern
                ? format(*capture.pattern)
                : doc_manager_.concat({doc_manager_.text(capture.is_mut ? "mut " : ""),
                                       doc_manager_.text(modifier_prefix(capture.modifier)),
                                       format(capture.payload)}));
    }

    return doc_manager_.concat({
        doc_manager_.text(node.is_unrolled ? "unroll for " : "for "),
        doc_manager_.delimited(
            "(", ")", std::move(iterables), false, false, written(node.iterables_force_break)),
        doc_manager_.text(" "),
        doc_manager_.delimited(
            "|", "|", std::move(captures), false, false, written(node.captures_force_break)),
        doc_manager_.text(node.is_await ? " .await " : " "),
        format(node.block),
        node.non_break
            ? doc_manager_.concat({doc_manager_.text(" else "), tail_clause(id, *node.non_break)})
            : doc_manager_.nil(),
    });
}

auto formatter::format_param_type(explicit_type_id type, syntax::doc_id bound) -> syntax::doc_id {
    if (bound == doc_manager_.nil()) { return format(type); }
    auto_replacement_ = bound;
    const auto doc{format(type)};
    auto_replacement_.reset();
    return doc;
}

auto formatter::visit(node_id, const function_expr& node) -> syntax::doc_id {
    const auto impl_doc{[&](const std::vector<explicit_type_id>& interfaces,
                            const std::vector<region_name>&      regions) -> syntax::doc_id {
        // An interface after `impl` can't start with a `(`, as an `impl`'s own can't
        const auto outer{std::exchange(in_impl_head_, true)};
        const auto restore{gsl::finally([&] { in_impl_head_ = outer; })};
        const auto is_callable{[](explicit_type_id iface) {
            return iface.get_kind() == explicit_type_kind::FUNCTION;
        }};
        // `impl Fn(...)` renders itself
        if (interfaces.size() == 1 && regions.empty() && is_callable(interfaces.front())) {
            return format(interfaces.front());
        }
        std::vector<syntax::doc_id> parts;
        for (const auto iface : interfaces) {
            if (!parts.empty()) { parts.emplace_back(doc_manager_.text(" + ")); }
            parts.emplace_back(
                is_callable(iface)
                    ? callable_doc(iface, ast_.get_as<explicit_function_type>(iface), "Fn")
                    : format(iface));
        }
        for (const auto& region : regions) {
            parts.emplace_back(
                doc_manager_.owned(fmt::format("{}'{}", parts.empty() ? "" : " + ", region.name)));
        }
        if (interfaces.size() == 1 && regions.empty()) {
            return doc_manager_.concat({doc_manager_.text("impl "), parts.front()});
        }
        return doc_manager_.concat({doc_manager_.text("impl ("),
                                    doc_manager_.concat(std::move(parts)),
                                    doc_manager_.text(")")});
    }};

    // `impl I` / `impl (A + B)` parameters are stored desugared to `auto`; re-render the sugar.
    const auto impl_bound_for{[&](usize idx) -> syntax::doc_id {
        for (const auto& b : node.impl_bounds) {
            if (b.param_index == idx) { return impl_doc(b.interfaces, b.regions); }
        }
        return doc_manager_.nil();
    }};
    const auto return_doc{[&] {
        if (node.return_bound.empty() && node.return_regions.empty()) {
            return format(node.explicit_return_type);
        }
        return format_param_type(node.explicit_return_type,
                                 impl_doc(node.return_bound, node.return_regions));
    }};

    // The receiver leads, and a C-variadic `...` is taken to sit on the last parameter's line
    const usize lead{node.self ? 1UZ : 0UZ};
    const auto  named_count{lead + node.parameters.size()};
    const auto  named_end_line{[&](usize i) -> usize {
        if (i < lead) { return ast_.end_location_of(node.self->name).line; }
        const auto& param{node.parameters[i - lead]};
        if (param.default_value) { return ast_.end_location_of(*param.default_value).line; }
        if (param.explicit_type) { return ast_.end_location_of(*param.explicit_type).line; }
        return ast_.end_location_of(param.name).line;
    }};
    const auto  param_line{[&](usize i, bool end) -> usize {
        if (i == named_count) {
            return named_count == 0 ? ast_.location_of(node.explicit_return_type).line
                                    : named_end_line(i - 1);
        }
        if (end) { return named_end_line(i); }
        return i < lead ? ast_.location_of(node.self->name).line
                        : ast_.location_of(node.parameters[i - lead].name).line;
    }};
    const auto  render_param{[&](usize i) -> syntax::doc_id {
        if (i == named_count) { return doc_manager_.text("..."); }
        if (i < lead) {
            const auto how{modifier_prefix(node.self->modifier)};
            const auto prefix{node.self->region
                                  ? doc_manager_.owned(fmt::format(
                                        "&'{} {}", node.self->region->name, how.substr(1)))
                                  : doc_manager_.text(how)};
            return doc_manager_.concat({prefix, format(node.self->name)});
        }
        const auto  idx{i - lead};
        const auto& param{node.parameters[idx]};
        const auto  attributes{param.attributes
                                   ? doc_manager_.concat({attribute_list_doc(*param.attributes),
                                                          doc_manager_.text(" ")})
                                   : doc_manager_.nil()};
        // An untyped pack (`rest...`) has no type to render at all.
        if (param.is_pack && !param.explicit_type) {
            return doc_manager_.concat(
                {attributes,
                 doc_manager_.text(param.is_comptime_written ? "comptime " : ""),
                 format(param.name),
                 doc_manager_.text("...")});
        }
        return doc_manager_.concat(
            {attributes,
             doc_manager_.text(param.is_comptime_written ? "comptime " : ""),
             format(param.name),
             doc_manager_.text(": "),
             format_param_type(*param.explicit_type, impl_bound_for(idx)),
             doc_manager_.text(param.is_pack ? "..." : ""),
             param.default_value
                 ? doc_manager_.concat({doc_manager_.text(" = "), format(*param.default_value)})
                 : doc_manager_.nil()});
    }};
    // The `)` shares a line with the return type that follows it
    const auto param_count{named_count + (node.variadic ? 1 : 0)};
    const auto ret_line{ast_.location_of(node.explicit_return_type).line};
    auto       params{format_commented_items(
        param_count,
        param_count == 0 ? ret_line : std::max(ret_line, param_line(param_count - 1, true)),
        [&](usize i) { return param_line(i, false); },
        [&](usize i) { return param_line(i, true); },
        render_param)};

    const auto callconv_doc{format_callconv(node.conv, node.has_explicit_conv)};

    const auto attributes{
        node.attributes
            ? doc_manager_.concat({attribute_list_doc(*node.attributes), doc_manager_.text(" ")})
            : doc_manager_.nil()};
    const auto kind{node.kind == function_kind::ASYNC       ? doc_manager_.text("async ")
                    : node.kind == function_kind::GEN       ? doc_manager_.text("gen ")
                    : node.kind == function_kind::ASYNC_GEN ? doc_manager_.text("async gen ")
                                                            : doc_manager_.nil()};
    if (node.is_type_expr) {
        return doc_manager_.concat({
            attributes,
            kind,
            keyword_doc(node.is_extern ? "extern fn" : "fn", node.region_params),
            commented_delimited(
                "(", ")", std::move(params), false, true, written(node.params_force_break)),
            callconv_doc,
            doc_manager_.text(": "),
            return_doc(),
            where_doc(node.where_clause),
        });
    }

    // A capture clause stays on the return type's line, one capture per line when it breaks
    auto clause{doc_manager_.nil()};
    if (!node.captures.empty()) {
        std::vector<syntax::doc_id> captures;
        captures.reserve(node.captures.size());
        for (const auto& capture : node.captures) {
            const auto mode{[&] {
                switch (capture.how) {
                case closure_capture::mode::OWNED:      return "mut ";
                case closure_capture::mode::SHARED:     return "&";
                case closure_capture::mode::SHARED_MUT: return "&mut ";
                case closure_capture::mode::MOVE:       return "move ";
                case closure_capture::mode::MOVE_OWNED: return "move mut ";
                default:                                return "";
                }
            }()};
            captures.emplace_back(doc_manager_.concat({
                doc_manager_.text(mode),
                format(capture.name),
                capture.init
                    ? doc_manager_.concat({doc_manager_.text(" = "), format(**capture.init)})
                    : doc_manager_.nil(),
            }));
        }
        clause = doc_manager_.concat({
            doc_manager_.text(" "),
            doc_manager_.delimited(
                "|", "|", std::move(captures), false, true, written(node.captures_force_break)),
        });
    }

    return doc_manager_.concat({
        attributes,
        kind,
        keyword_doc("fn", node.region_params),
        commented_delimited(
            "(", ")", std::move(params), false, true, written(node.params_force_break)),
        callconv_doc,
        doc_manager_.text(": "),
        return_doc(),
        where_doc(node.where_clause),
        clause,
        doc_manager_.text(" "),
        format(*node.body),
    });
}

auto formatter::where_doc(const std::vector<where_item>& items) -> syntax::doc_id {
    if (items.empty()) { return doc_manager_.nil(); }
    std::vector<syntax::doc_id> docs;
    docs.reserve(items.size());
    for (const auto& item : items) {
        if (item.condition) {
            docs.emplace_back(doc_manager_.concat(
                {doc_manager_.text("("), format(*item.condition), doc_manager_.text(")")}));
            continue;
        }
        std::vector<syntax::doc_id> interfaces;
        interfaces.reserve(item.interfaces.size());
        for (const auto iface : item.interfaces) { interfaces.emplace_back(format(iface)); }
        for (const auto& region : item.regions) {
            interfaces.emplace_back(doc_manager_.owned(fmt::format("'{}", region.name)));
        }
        docs.emplace_back(doc_manager_.concat(
            {item.region ? doc_manager_.owned(fmt::format("'{}", item.region->name))
                         : format(*item.subject),
             doc_manager_.text(item.each ? "...: " : ": "),
             doc_manager_.join(std::move(interfaces), doc_manager_.text(" + "))}));
    }

    // One line when it fits, else one item per line after the commas
    return doc_manager_.group(doc_manager_.concat({
        doc_manager_.text(" where"),
        doc_manager_.nest(doc_manager_.concat({
            doc_manager_.line(),
            doc_manager_.join(std::move(docs),
                              doc_manager_.concat({doc_manager_.text(","), doc_manager_.line()})),
        })),
    }));
}

auto formatter::visit(node_id id, const identifier_expr& node) -> syntax::doc_id {
    if (id.get_token_type() == syntax::token_type_t::BUILTIN && !node.name.starts_with('@')) {
        return doc_manager_.owned(fmt::format("@{}", node.name));
    }
    // A `pub` member's name carries its level in place of `IDENT`
    const auto tt{id.get_token_type()};
    if ((tt == syntax::token_type_t::IDENT || access_of(tt) != access_level::FILE) &&
        syntax::identifier_needs_raw(node.name)) {
        return with_region_args(doc_manager_.owned(raw_identifier(node.name)),
                                ast_.region_args_of(id));
    }
    return with_region_args(doc_manager_.text(node.name), ast_.region_args_of(id));
}

auto formatter::visit(node_id id, const if_expr& node) -> syntax::doc_id {
    const auto head_clause{[&](const if_expr& n) -> syntax::doc_id {
        std::vector<syntax::doc_id> head{doc_manager_.text(n.runs_at_runtime      ? "if !comptime"
                                                           : n.comptime_condition ? "if comptime"
                                                                                  : "if")};
        if (n.condition) {
            head.emplace_back(doc_manager_.concat(
                {doc_manager_.text(" ("), format(*n.condition), doc_manager_.text(")")}));
        }
        if (n.payload_capture) {
            head.emplace_back(doc_manager_.concat(
                {doc_manager_.text(" "), format_capture(*n.payload_capture, false)}));
        }

        // A value arm too wide for its head's line moves under it before its own operands split
        if (n.alternate && ast_.get_as_opt<expr_stmt>(n.consequence)) {
            // A comment between the head and the value stays above the value, not inside it
            const auto leading{
                consume_leading_comments(ast_.location_of(n.consequence).line, false)};
            head.emplace_back(doc_manager_.group(doc_manager_.nest(
                doc_manager_.concat({doc_manager_.line(), leading, format(n.consequence)}))));
        } else if (n.alternate || ast_.get_as_opt<block_stmt>(n.consequence)) {
            head.emplace_back(doc_manager_.text(" "));
            head.emplace_back(n.alternate ? format(n.consequence) : tail_clause(id, n.consequence));
        } else {
            head.emplace_back(moved_body(id, n.consequence));
        }
        return doc_manager_.concat(std::move(head));
    }};

    // `if (c) { ... } else { ... }` keeps `} else {` on one line
    const bool block_form{ast_.get_as_opt<block_stmt>(node.consequence).has_value()};
    const auto chain_end_line{ast_.end_location_of(id).line};

    // Head plus every flattened `else` / `else if` arm, so the whole chain shares one break
    std::vector<syntax::doc_id> arms;
    bool                        force_break{false};
    const auto                  push_arm{[&](syntax::doc_id doc, node_id value_stmt) -> void {
        if (!block_form && ast_.end_location_of(value_stmt).line != chain_end_line) {
            const auto t{consume_trailing_comment(ast_.end_location_of(value_stmt).line)};
            if (t != doc_manager_.nil()) {
                // A `// comment` cannot sit mid-line, so the whole chain must break.
                doc         = doc_manager_.concat({doc, t});
                force_break = true;
            }
        }
        arms.emplace_back(doc);
    }};

    // Comments between an arm and the next `else` stay there instead of moving into its body
    std::vector<syntax::doc_id> before_else{doc_manager_.nil()};
    const auto                  comments_before_else{[&](node_id prev_value, node_id alt) {
        const auto trailing{consume_trailing_comment(ast_.end_location_of(prev_value).line)};
        const auto leading{consume_leading_comments(ast_.location_of(alt).line, false)};
        if (trailing == doc_manager_.nil() && leading == doc_manager_.nil()) {
            return doc_manager_.nil();
        }
        force_break = true;
        return doc_manager_.concat({trailing, doc_manager_.hard_line(), leading});
    }};

    push_arm(head_clause(node), node.consequence);
    for (gsl::not_null<const if_expr*> cur{&node}; cur->alternate;) {
        const auto alt{*cur->alternate};
        before_else.emplace_back(comments_before_else(cur->consequence, alt));
        const auto es{ast_.get_as_opt<expr_stmt>(alt)};
        const auto next{es ? ast_.get_as_opt<if_expr>(es->expression) : stdx::none};
        // `else |e| if ...` keeps its capture, so it isn't flattened into an `else if` arm
        if (next && !cur->else_capture) {
            push_arm(doc_manager_.concat({doc_manager_.text("else "), head_clause(*next)}),
                     next->consequence);
            cur = next.get();
        } else if (is_assignment(alt) && !cur->else_capture) {
            push_arm(doc_manager_.concat({doc_manager_.text("else"), moved_body(id, alt)}), alt);
            break;
        } else {
            push_arm(
                doc_manager_.concat({doc_manager_.text("else "),
                                     cur->else_capture ? format_capture(*cur->else_capture, true)
                                                       : doc_manager_.nil(),
                                     tail_clause(id, alt)}),
                alt);
            break;
        }
    }

    if (arms.size() == 1) { return arms.front(); }

    if (block_form) {
        std::vector<syntax::doc_id> parts{arms.front()};
        for (usize i{1}; i < arms.size(); ++i) {
            parts.emplace_back(before_else[i] == doc_manager_.nil() ? doc_manager_.text(" ")
                                                                    : before_else[i]);
            parts.emplace_back(arms[i]);
        }
        return doc_manager_.concat(std::move(parts));
    }

    std::vector<syntax::doc_id> tail;
    for (usize i{1}; i < arms.size(); ++i) {
        tail.emplace_back(before_else[i] == doc_manager_.nil() ? doc_manager_.line()
                                                               : before_else[i]);
        tail.emplace_back(arms[i]);
    }
    return doc_manager_.group(
        doc_manager_.concat(
            {arms.front(), doc_manager_.nest(doc_manager_.concat(std::move(tail)))}),
        force_break);
}

auto formatter::visit(node_id, const index_expr& node) -> syntax::doc_id {
    const auto array{operand(node_id{node.array})};
    const auto index{
        doc_manager_.concat({doc_manager_.text("["), format(node.index), doc_manager_.text("]")})};
    return with_suffix(doc_manager_.concat({array, index}), array, index);
}

auto formatter::visit(node_id, const infinite_loop_expr& node) -> syntax::doc_id {
    return doc_manager_.concat(
        {doc_manager_.text(node.is_unrolled ? "unroll loop " : "loop "), format(node.block)});
}

auto formatter::visit(node_id id, const assignment_expr& node) -> syntax::doc_id {
    const auto lhs{operand(node.lhs)};
    const auto comment{consume_operator_comment(ast_.end_location_of(node.lhs).line, node.rhs)};
    if (comment == doc_manager_.nil()) {
        return doc_manager_.concat({lhs,
                                    doc_manager_.text(" "),
                                    doc_manager_.text(operator_spelling(id.get_token_type())),
                                    doc_manager_.assigned(chained(format(node.rhs)))});
    }
    return doc_manager_.group(
        doc_manager_.concat({
            lhs,
            doc_manager_.text(" "),
            doc_manager_.text(operator_spelling(id.get_token_type())),
            doc_manager_.nest(doc_manager_.concat({operand_break(comment), format(node.rhs)})),
        }),
        comment != doc_manager_.nil());
}

auto formatter::visit(node_id id, const binary_expr& node) -> syntax::doc_id {
    // A run of operators of one precedence, `a + b - c`, breaks as one chain of operands
    const auto           precedence{[&](node_id n) -> stdx::option<syntax::bind_precedence> {
        if (n.get_kind() != node_kind::BINARY_EXPRESSION || ast_.paren_depth_of(n) != 0) {
            return stdx::none;
        }
        return syntax::binding::try_get_from(n.get_token_type()).transform([](syntax::binding b) {
            return b.precedence;
        });
    }};
    const auto           chain_precedence{precedence(id)};
    std::vector<node_id> operators{id};
    node_id              first{node.lhs};
    while (chain_precedence && precedence(first) == chain_precedence) {
        operators.emplace_back(first);
        first = node_id{ast_.get_as<binary_expr>(first).lhs};
    }
    std::ranges::reverse(operators);

    // All but the last carries its operator, and a separator breaks if the next operand doesn't fit
    std::vector<syntax::doc_id>               parts;
    std::vector<stdx::option<syntax::doc_id>> heads;
    auto                                      operand_doc{operand(first)};
    bool                                      force_break{false};
    for (usize i{0}; i < operators.size(); ++i) {
        const auto  op{operators[i]};
        const auto& binary{ast_.get_as<binary_expr>(op)};
        const auto  rhs{node_id{binary.rhs}};
        const auto  comment{consume_operator_comment(ast_.end_location_of(binary.lhs).line, rhs)};
        parts.emplace_back(
            doc_manager_.concat({operand_doc,
                                 doc_manager_.text(" "),
                                 doc_manager_.text(operator_spelling(op.get_token_type()))}));
        force_break = force_break || comment != doc_manager_.nil();

        // After an operand that broke, like a closure's body, the fill decides from its last line.
        // Only the last operand has no operator after it to fall into an `if`'s body
        operand_doc = i + 1 == operators.size() ? format(rhs) : operand(rhs);
        parts.emplace_back(operand_break(comment));
        heads.emplace_back(comment == doc_manager_.nil() ? chain_head(operand_doc) : stdx::none);
    }
    parts.emplace_back(operand_doc);
    return doc_manager_.group(doc_manager_.fill(std::move(parts), std::move(heads)), force_break);
}

auto formatter::operand(node_id id) -> syntax::doc_id {
    // An `if` reaches as far right as it can, so one followed by an operator or a postfix needs
    // parentheses to stay whole
    if (id.get_kind() != node_kind::IF_EXPRESSION || ast_.paren_depth_of(id) != 0) {
        return format(id);
    }
    // The `)` added here ends its last arm, whatever followed the arm's `;` in the source
    const auto outer{std::exchange(closed_after_, ast_.end_location_of(id))};
    const auto doc{format(id)};
    closed_after_ = outer;
    return doc_manager_.concat({doc_manager_.text("("), doc, doc_manager_.text(")")});
}

auto formatter::member_object(node_id id) -> syntax::doc_id {
    // `0.x` would lex as the start of a float
    if (id.get_kind() == node_kind::INT_LITERAL_EXPRESSION && ast_.paren_depth_of(id) == 0) {
        if (in_impl_head_) { return doc_manager_.concat({format(id), doc_manager_.text(" ")}); }
        return doc_manager_.concat({doc_manager_.text("("), format(id), doc_manager_.text(")")});
    }
    return operand(id);
}

auto formatter::chain_head(syntax::doc_id operand) -> stdx::option<syntax::doc_id> {
    // A parenthesized chain is `(`, its group of operands, and `)`
    const auto outer{doc_manager_[operand].as_opt<syntax::docs::concat>()};
    if (!outer || outer->children.size() != 3) { return stdx::none; }
    const auto open{outer->children[0]};
    const auto group{doc_manager_[outer->children[1]].as_opt<syntax::docs::group>()};
    if (!group) { return stdx::none; }
    const auto fill{doc_manager_[group->child].as_opt<syntax::docs::fill>()};
    if (!fill) { return stdx::none; }
    const auto first{fill->parts.front()};
    return doc_manager_.concat({open, first});
}

auto formatter::member_name(identifier_handle member) -> syntax::doc_id {
    // After `.` a keyword needs no `@"..."`: `.weak`, `x.type`. `x.await` awaits `x`
    const auto& name{ast_.get_as<identifier_expr>(member).name};
    if (name != "_" && name != "await" && syntax::token_type::is_valid_identifier_name(name)) {
        return doc_manager_.text(name);
    }
    return format(member);
}

auto formatter::visit(node_id id, const dot_expr& node) -> syntax::doc_id {
    const node_id object_id{node.object};
    const auto    object{member_object(object_id)};
    // A comment between the two ends the object's line, or has lines of its own
    const auto end_line{ast_.end_location_of(object_id).line};
    const auto member_line{ast_.location_of(node.member).line};
    const bool apart{member_line > end_line && ast_.region_args_of(id).empty()};
    const auto trailing{apart ? consume_trailing_comment(end_line) : doc_manager_.nil()};
    const auto leading{apart ? consume_leading_comments(member_line, false) : doc_manager_.nil()};
    const auto member{doc_manager_.concat({doc_manager_.text("."), member_name(node.member)})};
    const auto plain{doc_manager_.concat({object, member})};
    if (!ast_.region_args_of(id).empty()) {
        return with_region_args(plain, ast_.region_args_of(id));
    }

    auto       chain{chain_of(object)};
    const bool heads{chain.links.empty() && !chain.tail_commented};
    if (trailing != doc_manager_.nil() || leading != doc_manager_.nil()) {
        if (heads) {
            chain.head = doc_manager_.concat({chain.head, chain.tail});
        } else if (chain.tail_commented) {
            chain.links.emplace_back(chain.tail);
        } else {
            chain.links.back() = doc_manager_.concat({chain.links.back(), chain.tail});
        }
        auto& before{chain.links.empty() ? chain.head : chain.links.back()};
        before               = doc_manager_.concat({before, trailing});
        chain.tail           = doc_manager_.concat({leading, member});
        chain.tail_commented = true;
        chain.commented      = true;
    } else if (heads) {
        // Fields before the first call are part of what it is called on
        chain.head = doc_manager_.concat({chain.head, chain.tail});
        chain.tail = member;
    } else if (chain.tail_commented) {
        chain.tail = doc_manager_.concat({chain.tail, member});
    } else {
        // A field after a call belongs to that call
        chain.links.back() = doc_manager_.concat({chain.links.back(), chain.tail});
        chain.tail         = member;
    }
    return keep_chain(std::move(chain), plain);
}

auto formatter::visit(node_id id, const range_expr& node) -> syntax::doc_id {
    // `..` right before a `.` would lex as `...`
    const auto op{operator_spelling(id.get_token_type())};
    const bool gap{
        node.rhs && op.ends_with('.') &&
        dot_follows(node.lhs ? ast_.end_location_of(*node.lhs) : ast_.location_of(id), op)};
    return doc_manager_.concat({node.lhs ? operand(*node.lhs) : doc_manager_.nil(),
                                doc_manager_.text(op),
                                gap ? doc_manager_.text(" ") : doc_manager_.nil(),
                                node.rhs ? format(*node.rhs) : doc_manager_.nil()});
}

auto formatter::visit(node_id id, const initializer_expr& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> parts;
    parts.emplace_back(node.object_type ? format(*node.object_type) : doc_manager_.text("."));

    const auto& inits{node.initializers};
    auto        items{format_commented_items(
        inits.size(),
        ast_.end_location_of(id).line,
        [&](usize i) {
            return inits[i].member ? ast_.location_of(*inits[i].member).line
                                   : first_line(node_id{inits[i].value});
        },
        [&](usize i) { return ast_.end_location_of(inits[i].value).line; },
        [&](usize i) {
            const auto& init{inits[i]};
            if (init.spread) {
                return doc_manager_.concat({format(init.value), doc_manager_.text("...")});
            }
            if (!init.member) { return format(init.value); }
            // `.|name|` keeps its short spelling
            if (init.shorthand) {
                return doc_manager_.concat({doc_manager_.text("."), format(init.value)});
            }
            return doc_manager_.concat(
                {format(*init.member),
                 assigned_value(ast_.end_location_of(*init.member).line, init.value)});
        })};
    parts.emplace_back(commented_delimited(
        "{", "}", std::move(items), true, true, written(node.initializers_force_break)));

    return doc_manager_.concat(std::move(parts));
}

auto formatter::visit(node_id, const label_expr& node) -> syntax::doc_id {
    if (node.name) {
        // `comptime blk: { ... }` keeps `comptime` ahead of the label, where it's written
        const bool comptime_block{node.is_comptime(ast_)};
        label_wrote_comptime_ = comptime_block;
        const auto name{format(*node.name)};
        const auto outer{std::exchange(label_body_, node_id{node.body})};
        const auto body{format(node.body)};
        label_body_ = outer;
        return doc_manager_.concat(
            {comptime_block ? doc_manager_.text("comptime ") : doc_manager_.nil(),
             name,
             doc_manager_.text(": "),
             body});
    }
    return format(node.body);
}

auto formatter::visit(node_id id, const match_expr& node) -> syntax::doc_id {
    const auto& match_end{ast_.end_location_of(id)};

    std::vector<syntax::doc_id> arms;
    std::vector<syntax::doc_id> arm_trailers;
    for (usize arm_idx{0}; arm_idx < node.arms.size(); ++arm_idx) {
        const auto& arm{node.arms[arm_idx]};
        const auto& start_loc{ast_.location_of(arm.primary_pattern())};
        const auto  leading{consume_leading_comments(start_loc.line, !arms.empty())};

        std::vector<syntax::doc_id> parts;
        std::vector<syntax::doc_id> pattern_docs;
        pattern_docs.reserve(arm.patterns.size());
        for (const auto& pattern : arm.patterns) {
            pattern_docs.emplace_back(
                arm.is_unrolled
                    ? doc_manager_.concat({doc_manager_.text("unroll "), format(pattern)})
                    : format(pattern));
        }
        const auto guard{arm.guard ? stdx::option<syntax::doc_id>{format(*arm.guard)} : stdx::none};
        const bool moves{is_assignment(arm.dispatch)};
        parts.emplace_back(alternatives_head(
            std::move(pattern_docs), written(arm.force_break), guard, moves ? "=>" : "=> "));
        parts.emplace_back(moves ? moved_body(stdx::none, arm.dispatch)
                                 : tail_clause(stdx::none, arm.dispatch));

        const auto end_line{ast_.end_location_of(arm.dispatch).line};
        auto       arm_doc{doc_manager_.concat(std::move(parts))};
        const auto next_line{arm_idx + 1 < node.arms.size()
                                 ? ast_.location_of(node.arms[arm_idx + 1].primary_pattern()).line
                                 : match_end.line};
        // A per-arm trailing comment must land after the arm's separator comma
        auto trailing{next_line > end_line ? consume_trailing_comment(end_line)
                                           : doc_manager_.nil()};
        if (leading != doc_manager_.nil()) { arm_doc = doc_manager_.concat({leading, arm_doc}); }
        arms.emplace_back(arm_doc);
        arm_trailers.emplace_back(trailing);
    }

    const bool brace_on_own_line{
        node.arms.empty() || match_end.line > ast_.end_location_of(node.arms.back().dispatch).line};
    // Only what comes before the closing brace, whose column is just before the match's end
    const auto dangling{brace_on_own_line
                            ? consume_dangling_comments(match_end.line, match_end.column - 1)
                            : doc_manager_.nil()};
    const auto head{doc_manager_.concat({
        doc_manager_.text(node.is_comptime ? "match comptime (" : "match ("),
        format(node.matcher),
        doc_manager_.text(") "),
    })};

    // A comment isn't an arm, so it follows the last arm's comma rather than taking one itself
    if (dangling != doc_manager_.nil() && !arm_trailers.empty()) {
        arm_trailers.back() =
            doc_manager_.concat({arm_trailers.back(), doc_manager_.hard_line(), dangling});
    }

    return doc_manager_.concat({
        head,
        doc_manager_.delimited("{",
                               "}",
                               std::move(arms),
                               std::move(arm_trailers),
                               true,
                               true,
                               written(node.arms_force_break),
                               false,
                               syntax::written_list{node.arms_force_break}),
    });
}

auto formatter::visit(node_id id, const reference_expr& node) -> syntax::doc_id {
    const auto op{operator_spelling(id.get_token_type())};
    return doc_manager_.concat({doc_manager_.text(op),
                                prefix_needs_gap(op) ? doc_manager_.text(" ") : doc_manager_.nil(),
                                format(node.rhs)});
}

auto formatter::visit(node_id id, const address_of_expr& node) -> syntax::doc_id {
    const auto op{operator_spelling(id.get_token_type())};
    return doc_manager_.concat({doc_manager_.text(op),
                                prefix_needs_gap(op) ? doc_manager_.text(" ") : doc_manager_.nil(),
                                format(node.rhs)});
}

auto formatter::visit(node_id id, const dereference_expr& node) -> syntax::doc_id {
    return doc_manager_.concat(
        {doc_manager_.text(operator_spelling(id.get_token_type())), format(node.rhs)});
}

auto formatter::visit(node_id, const comptime_expr& node) -> syntax::doc_id {
    return doc_manager_.concat({doc_manager_.text("comptime "), format(node.rhs)});
}

auto formatter::visit(node_id, const move_expr& node) -> syntax::doc_id {
    return doc_manager_.concat({doc_manager_.text("move "), format(node.rhs)});
}

auto formatter::visit(node_id id, const unary_expr& node) -> syntax::doc_id {
    // `- -x` keeps its space, since `--x` decrements; `-(-x)` stays as written in parens
    const auto op{id.get_token_type()};
    const auto rhs{ast::node_id{node.rhs}};
    const auto rhs_op{rhs.get_token_type()};
    const bool doubled{(op == syntax::token_type_t::MINUS || op == syntax::token_type_t::PLUS) &&
                       (rhs.get_kind() == node_kind::UNARY_EXPRESSION ||
                        rhs.get_kind() == node_kind::STEP_EXPRESSION) &&
                       (rhs_op == op || rhs_op == syntax::token_type_t::MINUS_MINUS ||
                        rhs_op == syntax::token_type_t::PLUS_PLUS)};
    return doc_manager_.concat({doc_manager_.text(operator_spelling(op)),
                                doubled ? doc_manager_.text(" ") : doc_manager_.nil(),
                                format(node.rhs)});
}

auto formatter::visit(node_id id, const unwrap_expr& node) -> syntax::doc_id {
    const auto value{operand(node.operand)};
    const auto op{doc_manager_.text(operator_spelling(id.get_token_type()))};
    return with_suffix(doc_manager_.concat({value, op}), value, op);
}

auto formatter::visit(node_id, const await_expr& node) -> syntax::doc_id {
    const auto value{operand(node.operand)};
    const auto await{doc_manager_.text(".await")};
    return with_suffix(doc_manager_.concat({value, await}), value, await);
}

auto formatter::visit(node_id, const with_expr& node) -> syntax::doc_id {
    // The literal breaks after its `.{`, so the overrides open on the base's line
    return doc_manager_.concat(
        {operand(node.base), doc_manager_.text(" with "), format(node.overrides)});
}

auto formatter::visit(node_id id, const step_expr& node) -> syntax::doc_id {
    const auto op{doc_manager_.text(operator_spelling(id.get_token_type()))};
    if (node.is_prefix) { return doc_manager_.concat({op, format(node.operand)}); }
    return doc_manager_.concat({operand(node.operand), op});
}

auto formatter::visit(node_id, const implicit_access_expr& node) -> syntax::doc_id {
    return doc_manager_.concat({doc_manager_.text("."), member_name(node.member)});
}

#define MAKE_VERBATIM_FORMAT(Type, txt)                                                   \
    auto formatter::visit([[maybe_unused]] node_id id, [[maybe_unused]] const Type& node) \
        -> syntax::doc_id {                                                               \
        return doc_manager_.text(txt);                                                    \
    }

auto formatter::assigned_value(usize operator_line, node_id value) -> syntax::doc_id {
    const auto comment{consume_operator_comment(operator_line, value)};
    const auto value_doc{chained(format(value))};
    if (comment != doc_manager_.nil()) {
        return doc_manager_.concat({doc_manager_.text(" ="),
                                    doc_manager_.nest(doc_manager_.concat(
                                        {comment,
                                         doc_manager_.hard_line(),
                                         doc_manager_.without_trailing_hard_line(value_doc)})),
                                    value.get_token_type() == syntax::token_type_t::MULTILINE_STRING
                                        ? doc_manager_.hard_line()
                                        : doc_manager_.nil()});
    }
    if (value.get_token_type() != syntax::token_type_t::MULTILINE_STRING) {
        return doc_manager_.concat({doc_manager_.text(" ="), doc_manager_.assigned(value_doc)});
    }
    // What follows the string (`;`, `,`) goes back to the outer indent on the next line
    return doc_manager_.concat({
        doc_manager_.text(" ="),
        doc_manager_.nest(doc_manager_.concat(
            {doc_manager_.hard_line(), doc_manager_.without_trailing_hard_line(value_doc)})),
        doc_manager_.hard_line(),
    });
}

auto formatter::visit(node_id id, const string_expr& node) -> syntax::doc_id {
    if (id.get_token_type() != syntax::token_type_t::MULTILINE_STRING) {
        return doc_manager_.text(node.spelling);
    }

    std::vector<syntax::doc_id> parts;
    std::string_view            rest{node.spelling};
    auto                        first{true};
    while (true) {
        const auto newline_pos{rest.find('\n')};
        const auto no_newline{newline_pos == std::string_view::npos};
        auto       line{no_newline ? rest : stdx::string::substr(rest, 0, newline_pos)};

        if (!first) {
            usize marker{0};
            while (marker < line.size() && (line[marker] == ' ' || line[marker] == '\t')) {
                marker += 1;
            }
            if (marker + 1 < line.size() && line[marker] == '\\' && line[marker + 1] == '\\') {
                line = stdx::string::substr(line, marker + 2);
            }
        }

        parts.emplace_back(doc_manager_.text("\\\\"));
        parts.emplace_back(doc_manager_.text(line));
        parts.emplace_back(doc_manager_.hard_line());

        if (no_newline) { break; }
        rest  = stdx::string::substr(rest, newline_pos + 1);
        first = false;
    }

    return doc_manager_.concat(std::move(parts));
}

MAKE_VERBATIM_FORMAT(int_literal_expr, node.spelling)
MAKE_VERBATIM_FORMAT(float_literal_expr, node.spelling)
MAKE_VERBATIM_FORMAT(bool_expr,
                     id.get_token_type() == syntax::token_type_t::BOOLEAN_TRUE ? "true" : "false")
MAKE_VERBATIM_FORMAT(void_expr, "{}")
MAKE_VERBATIM_FORMAT(undefined_expr, "undefined")
MAKE_VERBATIM_FORMAT(nullptr_expr, "nullptr")
MAKE_VERBATIM_FORMAT(unreachable_expr, "unreachable")

auto formatter::visit(node_id, const error_expr&) -> syntax::doc_id {
    UNREACHABLE("A tree with syntax errors is never formatted");
}

auto formatter::visit(node_id, const type_expr& node) -> syntax::doc_id {
    return format(node.type);
}

auto formatter::visit(node_id id, const struct_expr& node) -> syntax::doc_id {
    return format_struct(node, ast_.end_location_of(id).line);
}

auto formatter::visit(node_id id, const union_expr& node) -> syntax::doc_id {
    return format_union(node, ast_.end_location_of(id).line);
}

auto formatter::visit(node_id id, const interface_expr& node) -> syntax::doc_id {
    return format_interface(node, ast_.end_location_of(id).line);
}

auto formatter::visit(node_id id, const while_loop_expr& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text(node.is_unrolled ? "unroll while (" : "while ("),
        format(node.condition),
        doc_manager_.text(")"),
        node.payload_capture
            ? doc_manager_.concat({doc_manager_.text(" "), format_capture(*node.payload_capture)})
            : doc_manager_.nil(),
        node.continuation
            ? doc_manager_.concat(
                  {doc_manager_.text(" : ("), format(*node.continuation), doc_manager_.text(")")})
            : doc_manager_.nil(),
        doc_manager_.text(" "),
        format(node.block),
        node.non_break
            ? doc_manager_.concat({doc_manager_.text(" else "),
                                   node.else_capture ? format_capture(*node.else_capture, true)
                                                     : doc_manager_.nil(),
                                   tail_clause(id, *node.non_break)})
            : doc_manager_.nil(),
    });
}

auto formatter::visit(node_id id, const cfg_value_expr& node) -> syntax::doc_id {
    if (node.predicate) {
        return doc_manager_.concat({
            doc_manager_.text("@cfgValue("),
            format(*node.predicate),
            doc_manager_.text(")"),
        });
    }

    // The fallback's `_` is taken to sit on its value's line
    const auto& guards{node.guards};
    auto        arms{format_commented_items(
        guards.size() + (node.fallback ? 1 : 0),
        ast_.end_location_of(id).line,
        [&](usize i) {
            return i < guards.size() ? ast_.location_of(guards[i].predicates.front()).line
                                     : ast_.location_of(*node.fallback).line;
        },
        [&](usize i) {
            return ast_.end_location_of(i < guards.size() ? guards[i].value : *node.fallback).line;
        },
        [&](usize i) {
            if (i == guards.size()) {
                return doc_manager_.concat({doc_manager_.text("_ => "), format(*node.fallback)});
            }
            std::vector<syntax::doc_id> predicates;
            predicates.reserve(guards[i].predicates.size());
            for (const auto predicate : guards[i].predicates) {
                predicates.emplace_back(format(predicate));
            }
            return doc_manager_.concat(
                {alternatives_head(std::move(predicates), written(guards[i].force_break)),
                 format(guards[i].value)});
        })};

    return doc_manager_.concat({
        doc_manager_.text("@cfgValue"),
        commented_delimited(
            "(", ")", std::move(arms), true, true, written(node.guards_force_break)),
    });
}

auto formatter::visit(node_id, const cfg_stmt& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> parts;
    for (auto it{node.arms.begin()}; it != node.arms.end(); ++it) {
        parts.emplace_back(cfg_arm_head(it == node.arms.begin(), it->predicate));

        // Laid out like a block, keeping each item's comments and one author blank line between
        std::vector<syntax::doc_id> body;
        stdx::option<node_id>       previous;
        for (const auto& item : it->items) {
            const auto leading{
                consume_leading_comments(ast_.location_of(*item).line, !body.empty())};
            if (!body.empty()) {
                body.emplace_back(doc_manager_.hard_line());
                if (leading == doc_manager_.nil() && blank_line_between(*previous, *item)) {
                    body.emplace_back(doc_manager_.hard_line());
                }
            }
            auto       item_doc{format(item)};
            const auto trailing{consume_trailing_comment(ast_.end_location_of(*item).line)};
            if (trailing != doc_manager_.nil()) {
                item_doc = doc_manager_.concat({item_doc, trailing});
            }
            if (leading != doc_manager_.nil()) {
                item_doc = doc_manager_.concat({leading, item_doc});
            }
            body.emplace_back(item_doc);
            previous = *item;
        }
        if (body.empty()) {
            parts.emplace_back(empty_cfg_arm(it->close));
            continue;
        }
        if (it->close) {
            auto dangling{consume_dangling_comments(it->close->line, it->close->column)};
            if (dangling != doc_manager_.nil()) {
                body.emplace_back(doc_manager_.hard_line());
                body.emplace_back(dangling);
            }
        }
        parts.emplace_back(doc_manager_.concat({
            doc_manager_.text("{"),
            doc_manager_.nest(doc_manager_.concat(
                {doc_manager_.hard_line(), doc_manager_.concat(std::move(body))})),
            doc_manager_.hard_line(),
            doc_manager_.text("}"),
        }));
    }
    return doc_manager_.concat(std::move(parts));
}

auto formatter::visit(node_id id, const block_stmt& node) -> syntax::doc_id {
    const auto& block_start{ast_.location_of(id)};
    const auto& block_end{ast_.end_location_of(id)};
    const bool  writes_comptime{node.is_comptime && !std::exchange(label_wrote_comptime_, false)};

    // A comment after what follows the brace on its line trails that, a lone `}` included
    const auto first_line{
        node.statements.empty() ? block_end.line : ast_.location_of(*node.statements.front()).line};
    auto header_trailing{consume_own_trailing(block_start.line, first_line)};

    std::vector<syntax::doc_id> body;
    stdx::option<node_id>       previous;
    stdx::option<usize>         region_end;

    const auto& stmts{node.statements};
    const auto  stmt_start_line{[&](usize i) { return ast_.location_of(*stmts[i]).line; }};
    const auto  stmt_end_line{[&](usize i) { return ast_.end_location_of(*stmts[i]).line; }};
    for (usize i{0}; i < stmts.size(); ++i) {
        if (auto region{take_verbatim_region(
                i, stmts.size(), stmt_start_line, stmt_end_line, block_end.line, !body.empty())}) {
            if (!body.empty()) { body.emplace_back(doc_manager_.hard_line()); }
            body.emplace_back(region->doc);
            i += region->items - 1;
            previous   = *stmts[i];
            region_end = region->end_line;
            continue;
        }

        const auto& stmt{stmts[i]};
        const auto& stmt_start{ast_.location_of(*stmt)};
        const auto& stmt_end{ast_.end_location_of(*stmt)};

        const auto leading{consume_leading_comments(stmt_start.line, !body.empty())};

        if (!body.empty()) {
            body.emplace_back(doc_manager_.hard_line());
            if (leading == doc_manager_.nil() && blank_line_after(*previous, region_end, *stmt)) {
                body.emplace_back(doc_manager_.hard_line());
            }
        }
        region_end = stdx::none;

        auto stmt_doc{format(stmt)};
        // A comment on the closing brace's line follows the brace, as a `///` there must
        const auto trailing{consume_own_trailing(
            stmt_end.line, i + 1 < stmts.size() ? stmt_start_line(i + 1) : block_end.line)};
        if (trailing != doc_manager_.nil()) {
            stmt_doc = doc_manager_.concat({stmt_doc, trailing});
        }
        if (leading != doc_manager_.nil()) { stmt_doc = doc_manager_.concat({leading, stmt_doc}); }

        body.emplace_back(stmt_doc);
        previous = *stmt;
    }

    auto dangling{consume_dangling_comments(block_end.line, block_end.column)};
    if (dangling != doc_manager_.nil()) {
        if (!body.empty()) { body.emplace_back(doc_manager_.hard_line()); }
        body.emplace_back(dangling);
    }

    const auto open_brace{writes_comptime ? "comptime {" : "{"};
    if (body.empty()) {
        // A `//` comment runs to the end of its line, so the brace goes on the next
        if (header_trailing != doc_manager_.nil()) {
            return doc_manager_.concat({doc_manager_.text(open_brace),
                                        header_trailing,
                                        doc_manager_.hard_line(),
                                        doc_manager_.text("}")});
        }
        return doc_manager_.text(writes_comptime ? "comptime {}" : "{}");
    }

    std::vector<syntax::doc_id> open_parts;
    open_parts.emplace_back(doc_manager_.text(open_brace));
    if (header_trailing != doc_manager_.nil()) { open_parts.emplace_back(header_trailing); }

    return doc_manager_.concat({
        doc_manager_.concat(std::move(open_parts)),
        doc_manager_.nest(
            doc_manager_.concat({doc_manager_.hard_line(), doc_manager_.concat(std::move(body))})),
        doc_manager_.hard_line(),
        doc_manager_.text("}"),
    });
}

auto formatter::visit(node_id, const break_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text("break"),
        node.label ? doc_manager_.concat({doc_manager_.text(" :"), format(*node.label)})
                   : doc_manager_.nil(),
        node.expression
            ? doc_manager_.concat(
                  {doc_manager_.text(" "),
                   format_before_semicolon(*node.expression,
                                           [&] { return chained(format(*node.expression)); })})
            : doc_manager_.nil(),
        doc_manager_.text(";"),
    });
}

auto formatter::visit(node_id, const continue_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text("continue"),
        node.label ? doc_manager_.concat({doc_manager_.text(" :"), format(*node.label)})
                   : doc_manager_.nil(),
        doc_manager_.text(";"),
    });
}

auto formatter::visit(node_id, const decl_stmt& node) -> syntax::doc_id {
    const node_id written_name{node.destructure ? *node.destructure->pattern : *node.name};
    return doc_manager_.concat({
        with_attributes(node.attributes,
                        doc_manager_.concat({decl_prefix(node), format(written_name)})),
        node.explicit_type
            ? doc_manager_.concat({doc_manager_.text(": "), format(*node.explicit_type)})
            : doc_manager_.nil(),
        // A `let ... else` writes no `;` after its value, so a body there keeps its own
        node.value && node.destructure && node.destructure->otherwise
            ? assigned_value(node.explicit_type ? ast_.end_location_of(*node.explicit_type).line
                                                : ast_.end_location_of(written_name).line,
                             *node.value)
        : node.value
            ? format_before_semicolon(*node.value,
                                      [&] {
                                          return assigned_value(
                                              node.explicit_type
                                                  ? ast_.end_location_of(*node.explicit_type).line
                                                  : ast_.end_location_of(written_name).line,
                                              *node.value);
                                      })
            : doc_manager_.nil(),
        node.destructure && node.destructure->otherwise
            ? doc_manager_.concat({
                  doc_manager_.text(" else "),
                  node.destructure->else_capture
                      ? format_capture(*node.destructure->else_capture, true)
                      : doc_manager_.nil(),
                  format(*node.destructure->otherwise),
              })
            : doc_manager_.nil(),
        // An `else` ends in its own `;` or its block, as an `if` does
        node.destructure && node.destructure->otherwise ? doc_manager_.nil()
                                                        : doc_manager_.text(";"),
    });
}

auto formatter::visit(node_id, const defer_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({doc_manager_.text("defer "), format(node.deferred)});
}

auto formatter::visit(node_id, const errdefer_stmt& node) -> syntax::doc_id {
    if (node.capture) {
        return doc_manager_.concat({doc_manager_.text("errdefer "),
                                    format_capture(*node.capture, true),
                                    format(node.deferred)});
    }
    return doc_manager_.concat({doc_manager_.text("errdefer "), format(node.deferred)});
}

auto formatter::visit(node_id, const discard_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat(
        {doc_manager_.text("_ = "),
         format_before_semicolon(node.discarded, [&] { return chained(format(node.discarded)); }),
         doc_manager_.text(";")});
}

auto formatter::visit(node_id, const expr_stmt& node) -> syntax::doc_id {
    if (!node.terminated) { return chained(format(node.expression)); }
    return doc_manager_.concat(
        {format_before_semicolon(node.expression, [&] { return chained(format(node.expression)); }),
         doc_manager_.text(";")});
}

auto formatter::format_before_semicolon(node_id expr, const std::function<syntax::doc_id()>& doc)
    -> syntax::doc_id {
    const auto outer{std::exchange(semicolon_after_, ast_.end_location_of(expr))};
    const auto formatted{doc()};
    semicolon_after_ = outer;
    return formatted;
}

auto formatter::visit(node_id id, const import_stmt& node) -> syntax::doc_id {
    return with_attributes(
        node.attributes,
        doc_manager_.concat({
            doc_manager_.text(access_prefix(import_stmt::access(id))),
            doc_manager_.text(node.is_c_header ? "import c " : "import "),
            format(node.payload),
            node.taken   ? doc_manager_.concat({doc_manager_.text(" as "), format(**node.taken)})
            : node.alias ? doc_manager_.concat({doc_manager_.text(" as "), format(*node.alias)})
                         : doc_manager_.nil(),
            doc_manager_.text(";"),
        }));
}

auto formatter::visit(node_id, const return_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text("return"),
        node.expression
            ? doc_manager_.concat(
                  {doc_manager_.text(" "),
                   format_before_semicolon(*node.expression,
                                           [&] { return chained(format(*node.expression)); })})
            : doc_manager_.nil(),
        doc_manager_.text(";"),
    });
}

auto formatter::visit(node_id, const yield_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text("yield "),
        format_before_semicolon(node.value, [&] { return chained(format(node.value)); }),
        doc_manager_.text(";"),
    });
}

auto formatter::visit(node_id, const test_stmt& node) -> syntax::doc_id {
    return doc_manager_.concat({
        doc_manager_.text("test "),
        node.subject ? doc_manager_.concat({format(*node.subject), doc_manager_.text(" ")})
                     : doc_manager_.nil(),
        node.description ? doc_manager_.concat({format(*node.description), doc_manager_.text(" ")})
                         : doc_manager_.nil(),
        format(node.block),
    });
}

namespace {

// `impl` bodies always break like a `test { ... }` block rather than collapsing inline.
[[nodiscard]] auto force_broken_body(syntax::doc_manager& dm, std::vector<syntax::doc_id> entries)
    -> syntax::doc_id {
    if (entries.empty()) { return dm.text("{}"); }

    std::vector<syntax::doc_id> body;
    for (usize i{0}; i < entries.size(); ++i) {
        if (i != 0) { body.emplace_back(dm.hard_line()); }
        body.emplace_back(entries[i]);
    }
    return dm.concat({
        dm.text("{"),
        dm.nest(dm.concat({dm.hard_line(), dm.concat(std::move(body))})),
        dm.hard_line(),
        dm.text("}"),
    });
}

} // namespace

auto formatter::visit(node_id, const impl_stmt& node) -> syntax::doc_id {
    std::vector<syntax::doc_id> head{keyword_doc("impl", node.region_params)};

    if (!node.impl_params.empty()) {
        std::vector<syntax::doc_id> params;
        params.reserve(node.impl_params.size());
        for (const auto& param : node.impl_params) {
            params.emplace_back(doc_manager_.concat(
                {doc_manager_.text(param.is_comptime_written ? "comptime " : ""),
                 format(param.name),
                 doc_manager_.text(": "),
                 format(*param.explicit_type),
                 doc_manager_.text(param.is_pack ? "..." : "")}));
        }
        head.emplace_back(doc_manager_.delimited(
            "(", ")", std::move(params), false, false, written(node.impl_params_force_break)));
    }

    head.emplace_back(doc_manager_.text(" "));
    const auto outer{std::exchange(in_impl_head_, true)};
    if (node.interface_type) {
        if (node.negative) { head.emplace_back(doc_manager_.text("!")); }
        head.emplace_back(format(*node.interface_type));
        head.emplace_back(doc_manager_.text(" for "));
    }
    head.emplace_back(format(node.target_type));
    in_impl_head_ = outer;
    head.emplace_back(where_doc(node.where_clause));
    head.emplace_back(doc_manager_.text(" "));

    std::vector<syntax::doc_id> entries;
    format_members(entries, node.members, node.member_cfg_groups, {});
    // The body always breaks, so only the head is measured beside an attribute list
    return doc_manager_.concat({
        with_attributes(node.attributes, doc_manager_.concat(std::move(head))),
        force_broken_body(doc_manager_, std::move(entries)),
    });
}

auto formatter::visit(node_id, stdx::monostate) -> syntax::doc_id { return doc_manager_.text("_"); }

auto formatter::visit(explicit_type_id id, const identifier_expr& node) -> syntax::doc_id {
    if (auto_replacement_ && id.get_token_type() == syntax::token_type_t::AUTO_TYPE) {
        return with_modifier(id, *std::exchange(auto_replacement_, stdx::none));
    }
    const auto args{ast_.region_args_of(id)};
    // A modified type records its modifier's token, so its source says whether the name was raw
    if (syntax::identifier_needs_raw(node.name) &&
        (id.get_token_type() == syntax::token_type_t::IDENT || written_raw(id))) {
        return with_modifier(id,
                             with_region_args(doc_manager_.owned(raw_identifier(node.name)), args));
    }
    return with_modifier(id, with_region_args(doc_manager_.text(node.name), args));
}

auto formatter::visit(explicit_type_id id, const dot_expr& node) -> syntax::doc_id {
    return with_modifier(id,
                         with_region_args(doc_manager_.concat({member_object(node_id{node.object}),
                                                               doc_manager_.text("."),
                                                               member_name(node.member)}),
                                          ast_.region_args_of(id)));
}

auto formatter::visit(explicit_type_id id, const call_expr& node) -> syntax::doc_id {
    const auto callee{format(node.function)};
    const auto arg_line{[&](usize i, bool end) -> usize {
        return node.arguments[i].visit(
            [&](auto h) { return end ? ast_.end_location_of(h).line : ast_.location_of(h).line; });
    }};
    auto       args{format_commented_items(
        node.arguments.size(),
        ast_.end_location_of(id).line,
        [&](usize i) { return arg_line(i, false); },
        [&](usize i) { return arg_line(i, true); },
        [&](usize i) {
            // `Many(Ts...)` spreads a pack into the type's arguments
            const auto rendered{node.arguments[i].visit([&](auto h) { return format(h); })};
            const bool spread{i < node.pack_expansions.size() && node.pack_expansions[i]};
            return spread ? doc_manager_.concat({rendered, doc_manager_.text("...")}) : rendered;
        })};
    const auto lone{node.arguments.size() == 1 && !written(node.args_force_break)
                        ? node.arguments.front().as_opt<expr_handle>()
                        : stdx::none};
    const auto last{node.arguments.size() > 1 && !written(node.args_force_break)
                        ? node.arguments.back().as_opt<expr_handle>()
                        : stdx::none};
    return with_modifier(id,
                         call_arguments(callee,
                                        std::move(args),
                                        {
                                            .lone_aggregate = lone && ends_with_aggregate(*lone),
                                            .lone_bracket   = lone && opens_bracket(*lone),
                                            .last_aggregate = last && ends_with_aggregate(*last),
                                        },
                                        false,
                                        written(node.args_force_break)));
}

auto formatter::visit(explicit_type_id id, const explicit_function_type& node) -> syntax::doc_id {
    if (const auto region{ast_.region_args_of(id)}; !region.empty()) {
        return doc_manager_.concat(
            {callable_doc(id, node, "dyn (Fn"),
             doc_manager_.owned(fmt::format(" + '{})", region.front().name))});
    }
    return callable_doc(id,
                        node,
                        node.is_dyn_fn    ? "dyn Fn"
                        : node.is_impl_fn ? "impl Fn"
                        : node.is_extern  ? "extern fn"
                                          : "fn");
}

auto formatter::callable_doc(explicit_type_id              id,
                             const explicit_function_type& node,
                             std::string_view              keyword) -> syntax::doc_id {
    // A C-variadic `...` is taken to sit on the last parameter's line
    const auto& types{node.parameter_types};
    const auto  ret_line{ast_.location_of(node.explicit_return_type).line};
    const auto  type_end_line{[&](usize i) -> usize {
        if (i < types.size()) { return ast_.end_location_of(types[i]).line; }
        return types.empty() ? ret_line : ast_.end_location_of(types.back()).line;
    }};
    const auto  type_start_line{[&](usize i) -> usize {
        if (i == types.size()) { return type_end_line(i); }
        return i < node.parameter_names.size() ? ast_.location_of(node.parameter_names[i]).line
                                               : ast_.location_of(types[i]).line;
    }};
    const auto  count{types.size() + (node.variadic ? 1 : 0)};
    auto        params{format_commented_items(
        count,
        // The `)` shares a line with the return type, unless that was left implicit
        count == 0 ? ret_line : std::max(ret_line, type_end_line(count - 1)),
        type_start_line,
        type_end_line,
        [&](usize i) -> syntax::doc_id {
            if (i == types.size()) { return doc_manager_.text("..."); }
            if (i >= node.parameter_names.size()) { return format(types[i]); }
            return doc_manager_.concat(
                {format(node.parameter_names[i]), doc_manager_.text(": "), format(types[i])});
        })};

    const auto callconv_doc{format_callconv(node.conv, node.has_explicit_conv)};

    return with_modifier(
        id,
        doc_manager_.concat({
            keyword_doc(keyword, node.region_params),
            commented_delimited(
                "(", ")", std::move(params), false, false, written(node.params_force_break)),
            callconv_doc,
            doc_manager_.text(": "),
            format(node.explicit_return_type),
        }));
}

auto formatter::visit(explicit_type_id id, const explicit_type_id& node) -> syntax::doc_id {
    return with_modifier(id, format(node));
}

auto formatter::visit(explicit_type_id id, const struct_expr& node) -> syntax::doc_id {
    return with_modifier(id, format_struct(node, ast_.end_location_of(id).line));
}

auto formatter::visit(explicit_type_id id, const enum_expr& node) -> syntax::doc_id {
    return with_modifier(id, format_enum(node, ast_.end_location_of(id).line));
}

auto formatter::visit(explicit_type_id id, const union_expr& node) -> syntax::doc_id {
    return with_modifier(id, format_union(node, ast_.end_location_of(id).line));
}

auto formatter::visit(explicit_type_id id, const interface_expr& node) -> syntax::doc_id {
    return with_modifier(id, format_interface(node, ast_.end_location_of(id).line));
}

auto formatter::visit(explicit_type_id id, const explicit_array_type& node) -> syntax::doc_id {
    const auto region{ast_.slice_region_of(id)};
    return with_modifier(
        id,
        doc_manager_.concat({
            doc_manager_.text("["),
            node.dimension ? format(*node.dimension) : doc_manager_.nil(),
            node.null_terminated ? doc_manager_.text(":0") : doc_manager_.nil(),
            doc_manager_.text("]"),
            region ? doc_manager_.owned(fmt::format("'{} ", region->name)) : doc_manager_.nil(),
            node.alignment ? doc_manager_.concat({doc_manager_.text("align("),
                                                  format(*node.alignment),
                                                  doc_manager_.text(") ")})
                           : doc_manager_.nil(),
            node.mut_elements    ? doc_manager_.text("mut ")
            : node.poly_elements ? doc_manager_.text("mut? ")
                                 : doc_manager_.nil(),
            format(node.inner_explicit_type),
        }));
}

auto formatter::visit(explicit_type_id id, const explicit_aligned_type& node) -> syntax::doc_id {
    const bool mut{id.get_modifier().is_mutable_ptr()};
    return doc_manager_.concat({doc_manager_.text("^align("),
                                format(node.alignment),
                                doc_manager_.text(mut ? ") mut " : ") "),
                                format(node.pointee)});
}

auto formatter::visit(explicit_type_id id, const explicit_expr_type& node) -> syntax::doc_id {
    return with_modifier(id, format(node.expr));
}

auto formatter::visit(explicit_type_id id, const explicit_dyn_type& node) -> syntax::doc_id {
    const auto                  region{ast_.region_args_of(id)};
    std::vector<syntax::doc_id> parts{doc_manager_.text(node.negated     ? "!"
                                                        : node.bare      ? ""
                                                        : region.empty() ? "dyn "
                                                                         : "dyn ("),
                                      format(node.interface_type)};
    if (!node.assoc_bindings.empty()) {
        std::vector<syntax::doc_id> binds;
        binds.reserve(node.assoc_bindings.size());
        for (const auto& b : node.assoc_bindings) {
            binds.emplace_back(
                doc_manager_.concat({format(b.name), doc_manager_.text(" = "), format(b.type)}));
        }
        parts.emplace_back(doc_manager_.delimited(
            "(", ")", std::move(binds), false, false, written(node.assoc_bindings_force_break)));
    }
    if (!region.empty()) {
        parts.emplace_back(doc_manager_.owned(fmt::format(" + '{})", region.front().name)));
    }
    return with_modifier(id, doc_manager_.concat(std::move(parts)));
}

} // namespace ghoti::ast
