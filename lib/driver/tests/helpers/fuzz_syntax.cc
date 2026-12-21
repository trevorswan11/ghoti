#include "helpers/fuzz_syntax.hh"

#include <array>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/syntax/parser.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests::fuzz {

namespace {

// Longer fragments mostly drag whole functions around, which declarations already do
constexpr usize MAX_FRAGMENT_LENGTH{400};
constexpr usize MAX_DECLARATION_LENGTH{2'000};

// Expression wrappers, with `$` standing for the wrapped expression
constexpr std::array EXPRESSION_WRAPPERS{
    "($)",
    "comptime $",
    "-$",
    "!$",
    "~$",
    "&$",
    "$.*",
    "$?",
    "$!",
    "$ + $",
    "$ == $",
    "@as(i32, $)",
    "@as(u65535, $)",
    "@intCast($)",
    "@truncate($)",
    "@bitCast($)",
    "@TypeOf($)",
    "@sizeOf(@TypeOf($))",
    "@typeInfo(@TypeOf($))",
    "@splat($)",
    "[_]@TypeOf($){ $, $ }",
    ".{ $ }",
    "if (true) $ else $",
    "blk: { break :blk $; }",
    "match ($) { else => $ }",
    "fn() { return $; }",
};

// Statement wrappers, with `$` standing for the wrapped statement
constexpr std::array STATEMENT_WRAPPERS{
    "{ $ }",
    "comptime { $ }",
    "defer { $ }",
    "errdefer { $ }",
    "if (true) { $ }",
    "loop { $ break; }",
    "while (false) { $ }",
    "$ $",
};

[[nodiscard]] auto pick(std::mt19937_64& rng, usize count) -> usize {
    return std::uniform_int_distribution<usize>{0, count - 1}(rng);
}

[[nodiscard]] auto kind_of(ast::node_kind node) -> fragment_kind {
    return node < ast::node_kind::BLOCK_STATEMENT ? fragment_kind::EXPRESSION
                                                  : fragment_kind::STATEMENT;
}

// Byte offsets of every line start
[[nodiscard]] auto line_starts(std::string_view source) -> std::vector<usize> {
    std::vector<usize> starts{0};
    for (usize i{0}; i < source.size(); ++i) {
        if (source[i] == '\n') { starts.emplace_back(i + 1); }
    }
    return starts;
}

[[nodiscard]] auto offset_of(const std::vector<usize>& starts, const source_location& at)
    -> stdx::option<usize> {
    if (at.line >= starts.size()) { return stdx::none; }
    return starts[at.line] + at.column;
}

[[nodiscard]] auto text_of(std::string_view source, const node_span& span) -> std::string_view {
    return stdx::string::substr(source, span.begin, span.end - span.begin);
}

[[nodiscard]] auto fill(std::string_view wrapper, std::string_view inner) -> std::string {
    std::string out;
    for (const char c : wrapper) {
        if (c == '$') {
            out += inner;
        } else {
            out += c;
        }
    }
    return out;
}

[[nodiscard]] auto with_newline(std::string_view text) -> std::string {
    std::string out{text};
    out += '\n';
    return out;
}

[[nodiscard]] auto splice(std::string_view source, usize begin, usize end, std::string_view with)
    -> std::string {
    std::string out{stdx::string::substr(source, 0, begin)};
    out += with;
    out += stdx::string::substr(source, end);
    return out;
}

// A random span of `kind`, if the program has one
[[nodiscard]] auto pick_span(const std::vector<node_span>& spans,
                             fragment_kind                 kind,
                             std::mt19937_64&              rng) -> stdx::option<const node_span&> {
    std::vector<usize> matching;
    for (usize i{0}; i < spans.size(); ++i) {
        if (spans[i].kind == kind) { matching.emplace_back(i); }
    }
    if (matching.empty()) { return stdx::none; }
    return spans[matching[pick(rng, matching.size())]];
}

} // namespace

auto node_spans(std::string_view source) -> std::vector<node_span> {
    syntax::parser parser{source};
    ghoti::arena   arena;
    ast::AST       ast;
    std::ignore = parser.consume(ast, arena);

    const auto             starts{line_starts(source)};
    std::vector<node_span> spans;
    const auto             add{[&](ast::node_id id, fragment_kind kind) {
        if (id.get_kind() == ast::node_kind::DISCARDED) { return; }
        const auto begin{offset_of(starts, ast.location_of(id))};
        const auto end{offset_of(starts, ast.end_location_of(id))};
        if (!begin || !end || *begin >= *end || *end > source.size()) { return; }
        spans.push_back({*begin, *end, kind, id.get_kind()});
    }};
    for (const auto id : ast.all_nodes()) { add(id, kind_of(id.get_kind())); }
    for (const auto root : ast.get_roots()) { add(root, fragment_kind::DECLARATION); }
    return spans;
}

auto fragment_pool::add(std::string_view source, const std::vector<node_span>& spans) -> void {
    for (const auto& span : spans) {
        const auto limit{span.kind == fragment_kind::DECLARATION ? MAX_DECLARATION_LENGTH
                                                                 : MAX_FRAGMENT_LENGTH};
        const auto text{text_of(source, span)};
        if (text.size() > limit || !seen_.emplace(text).second) { continue; }
        by_kind_[static_cast<usize>(span.kind)].emplace_back(text);
        if (span.kind != fragment_kind::DECLARATION) { by_node_[span.node].emplace_back(text); }
    }
}

auto fragment_pool::pick(fragment_kind                kind,
                         stdx::option<ast::node_kind> like,
                         std::mt19937_64&             rng) const -> stdx::option<std::string_view> {
    if (like && fuzz::pick(rng, 2) == 0) {
        if (const auto same{by_node_.find(*like)}; same != by_node_.end()) {
            return std::string_view{same->second[fuzz::pick(rng, same->second.size())]};
        }
    }
    const auto& pool{by_kind_[static_cast<usize>(kind)]};
    if (pool.empty()) { return stdx::none; }
    return std::string_view{pool[fuzz::pick(rng, pool.size())]};
}

auto fragment_pool::size() const noexcept -> usize {
    return by_kind_[0].size() + by_kind_[1].size() + by_kind_[2].size();
}

auto mutate_syntax(std::string_view              source,
                   const std::vector<node_span>& spans,
                   const fragment_pool&          pool,
                   std::mt19937_64&              rng) -> std::string {
    if (spans.empty()) { return std::string{source}; }

    enum edit : usize {
        REPLACE_FROM_POOL,
        REPLACE_FROM_PROGRAM,
        DELETE_STATEMENT,
        DUPLICATE_STATEMENT,
        SWAP,
        WRAP,
        INSERT_STATEMENT,
        INSERT_DECLARATION,
        EDIT_COUNT,
    };

    switch (pick(rng, EDIT_COUNT)) {
    case REPLACE_FROM_POOL: {
        const auto& span{spans[pick(rng, spans.size())]};
        if (const auto with{pool.pick(span.kind, span.node, rng)}) {
            return splice(source, span.begin, span.end, *with);
        }
        break;
    }
    case REPLACE_FROM_PROGRAM: {
        const auto& span{spans[pick(rng, spans.size())]};
        if (const auto other{pick_span(spans, span.kind, rng)}) {
            return splice(source, span.begin, span.end, std::string{text_of(source, *other)});
        }
        break;
    }
    case DELETE_STATEMENT:
        if (const auto span{pick_span(spans, fragment_kind::STATEMENT, rng)}) {
            return splice(source, span->begin, span->end, "");
        }
        break;
    case DUPLICATE_STATEMENT: {
        const auto kind{pick(rng, 2) == 0 ? fragment_kind::STATEMENT : fragment_kind::DECLARATION};
        if (const auto span{pick_span(spans, kind, rng)}) {
            const auto text{text_of(source, *span)};
            return splice(source, span->end, span->end, with_newline(text));
        }
        break;
    }
    case SWAP: {
        const auto& a{spans[pick(rng, spans.size())]};
        const auto  b{pick_span(spans, a.kind, rng)};
        if (!b) { break; }
        const auto& [first, second]{a.begin < b->begin ? std::pair{&a, &*b} : std::pair{&*b, &a}};
        if (first->end > second->begin) { break; }
        std::string out{stdx::string::substr(source, 0, first->begin)};
        out += text_of(source, *second);
        out += stdx::string::substr(source, first->end, second->begin - first->end);
        out += text_of(source, *first);
        out += stdx::string::substr(source, second->end);
        return out;
    }
    case WRAP: {
        const auto& span{spans[pick(rng, spans.size())]};
        const auto  wrapper{
            span.kind == fragment_kind::EXPRESSION
                ? std::string_view{EXPRESSION_WRAPPERS[pick(rng, EXPRESSION_WRAPPERS.size())]}
                : std::string_view{STATEMENT_WRAPPERS[pick(rng, STATEMENT_WRAPPERS.size())]}};
        return splice(source, span.begin, span.end, fill(wrapper, text_of(source, span)));
    }
    case INSERT_STATEMENT:
        if (const auto span{pick_span(spans, fragment_kind::STATEMENT, rng)}) {
            if (const auto with{pool.pick(fragment_kind::STATEMENT, stdx::none, rng)}) {
                return splice(source, span->begin, span->begin, with_newline(*with));
            }
        }
        break;
    case INSERT_DECLARATION:
        if (const auto with{pool.pick(fragment_kind::DECLARATION, stdx::none, rng)}) {
            const auto at{pick_span(spans, fragment_kind::DECLARATION, rng)};
            const auto offset{at ? at->begin : source.size()};
            return splice(source, offset, offset, with_newline(*with));
        }
        break;
    default: break;
    }
    return std::string{source};
}

} // namespace ghoti::tests::fuzz
