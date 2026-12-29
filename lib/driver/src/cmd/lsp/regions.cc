#include "driver/cmd/lsp/regions.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"
#include "support/string_utils.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::lsp {

namespace {

using syntax::token_t;
using syntax::token_type_t;

constexpr usize KIND_READ{2};
constexpr usize KIND_WRITE{3};

[[nodiscard]] auto span_of(const token_t& token) -> source_span {
    return {{token.line, token.column}, {token.line, token.column + token.slice.size()}};
}

[[nodiscard]] auto opens(token_type_t type) noexcept -> bool {
    return type == token_type_t::LBRACE || type == token_type_t::LPAREN ||
           type == token_type_t::LBRACKET || type == token_type_t::AT_LBRACKET;
}
[[nodiscard]] auto closes(token_type_t type) noexcept -> bool {
    return type == token_type_t::RBRACE || type == token_type_t::RPAREN ||
           type == token_type_t::RBRACKET;
}

// The token after the one closing `open`, or how many there are when nothing does
[[nodiscard]] auto past_bracket(gsl::span<const token_t> tokens, usize open) -> usize {
    usize depth{0};
    for (auto i{open}; i < tokens.size(); ++i) {
        if (opens(tokens[i].type)) { ++depth; }
        if (closes(tokens[i].type) && --depth == 0) { return i + 1; }
    }
    return tokens.size();
}

// Whether the brace after `type` holds a type's members rather than a function's body
[[nodiscard]] auto starts_type(token_type_t type) noexcept -> bool {
    return type == token_type_t::STRUCT || type == token_type_t::UNION ||
           type == token_type_t::ENUM || type == token_type_t::INTERFACE;
}

// The token past the region list that `<` at `open` starts, none for a comparison
[[nodiscard]] auto past_list(gsl::span<const token_t> tokens, usize open) -> stdx::opt_size {
    if (open + 1 >= tokens.size() || tokens[open].type != token_type_t::LT ||
        tokens[open + 1].type != token_type_t::REGION) {
        return stdx::none;
    }
    for (auto i{open + 1}; i < tokens.size(); ++i) {
        switch (tokens[i].type) {
        case token_type_t::REGION:
        case token_type_t::COMMA:
        case token_type_t::COLON:
        case token_type_t::PLUS:   break;
        case token_type_t::GT:     return i + 1;
        // One still being typed ends where nothing more of it follows
        default:                   return i;
        }
    }
    return tokens.size();
}

// Whether the function at `at` is a type, which has no body: whatever brace follows isn't its own
[[nodiscard]] auto is_function_type(gsl::span<const token_t> tokens, usize at) -> bool {
    // `async`, `gen` and `extern` come between what it follows and the `fn`
    while (at > 0 && (tokens[at - 1].type == token_type_t::EXTERN ||
                      (tokens[at - 1].type == token_type_t::IDENT &&
                       (tokens[at - 1].slice == "async" || tokens[at - 1].slice == "gen")))) {
        --at;
    }
    if (at == 0) { return false; }
    switch (tokens[at - 1].type) {
    case token_type_t::COLON:
    case token_type_t::CARET:
    case token_type_t::CARET_MUT:
    case token_type_t::BW_AND:
    case token_type_t::MUT:
    case token_type_t::RBRACKET:  return true;
    default:                      return false;
    }
}

// Where a function whose parameters open at `at` ends, and the brace of its body when it has one
struct function_end {
    usize          past;
    stdx::opt_size body{};
};
[[nodiscard]] auto end_of_function(gsl::span<const token_t> tokens, usize at, bool is_type)
    -> function_end {
    if (at < tokens.size() && tokens[at].type == token_type_t::LPAREN) {
        at = past_bracket(tokens, at);
    }
    bool in_where{false};
    bool in_type{false};
    while (at < tokens.size()) {
        const auto type{tokens[at].type};
        // The commas of `Pair<'a, 'b>` end nothing
        if (const auto list{past_list(tokens, at)}) {
            at = *list;
            continue;
        }
        if (type == token_type_t::LBRACE && !in_type) {
            return is_type ? function_end{at} : function_end{past_bracket(tokens, at), at};
        }
        if (opens(type)) {
            in_type = in_type && type != token_type_t::LBRACE;
            at      = past_bracket(tokens, at);
            continue;
        }
        // A type ends with whatever holds it, and only a `where` clause has a comma of its own
        const bool ends{closes(type) || type == token_type_t::SEMICOLON ||
                        type == token_type_t::ASSIGN || (type == token_type_t::COMMA && !in_where)};
        if (ends) { return {at}; }
        if (starts_type(type)) { in_type = true; }
        if (type == token_type_t::WHERE) { in_where = true; }
        if (type == token_type_t::BW_OR) {
            // A capture clause, whose commas are its own
            ++at;
            while (at < tokens.size() && tokens[at].type != token_type_t::BW_OR) { ++at; }
        }
        ++at;
    }
    return {tokens.size()};
}

// Where the braces of the type or impl whose header starts at `at` end
[[nodiscard]] auto end_of_braces(gsl::span<const token_t> tokens, usize at) -> usize {
    while (at < tokens.size() && tokens[at].type != token_type_t::LBRACE) {
        if (closes(tokens[at].type) || tokens[at].type == token_type_t::SEMICOLON) { return at; }
        at = opens(tokens[at].type) ? past_bracket(tokens, at) : at + 1;
    }
    return past_bracket(tokens, at);
}

[[nodiscard]] auto holds(const source_span& span, source_location at) -> bool {
    return !(at < span.start) && !(span.end < at);
}
[[nodiscard]] auto meet(const source_span& a, const source_span& b) -> bool {
    return a.start < b.end && b.start < a.end;
}

} // namespace

region_table::region_table(std::string_view source) {
    PROFILE_FUNCTION();
    std::vector<token_t> tokens;
    syntax::lexer        lexer{source};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        const bool comment{token.type == token_type_t::COMMENT ||
                           token.type == token_type_t::DOC_COMMENT ||
                           token.type == token_type_t::MODULE_DOC_COMMENT};
        if (!comment) { tokens.emplace_back(token); }
    }
    if (tokens.empty()) { return; }
    const auto end_before{[&](usize past) {
        // One that nothing closes goes on to the end of the file
        if (past >= tokens.size()) { return source_location{static_cast<usize>(-1), 0}; }
        return past == 0 ? source_location{} : span_of(tokens[past - 1]).end;
    }};

    // A region in a list is declared by it, unless it follows the `:` or the `+` of a bound
    std::vector<bool> declares(tokens.size());
    for (usize i{0}; i < tokens.size(); ++i) {
        const auto type{tokens[i].type};
        // `Fn<'a>(...)`, alone or among the bounds of a `dyn (...)` or an `impl (...)`
        const auto called{type == token_type_t::IDENT && tokens[i].slice == "Fn"
                              ? past_list(tokens, i + 1)
                              : stdx::none};
        const bool callable{called && *called < tokens.size() &&
                            tokens[*called].type == token_type_t::LPAREN};
        const bool function{type == token_type_t::FUNCTION || callable};
        const bool aggregate{type == token_type_t::STRUCT || type == token_type_t::UNION};
        if (!function && !aggregate && type != token_type_t::IMPL) { continue; }

        const auto  list{past_list(tokens, i + 1)};
        const auto  after{list.value_or(i + 1)};
        source_span scope{span_of(tokens[i]).start, {}};
        if (function) {
            const auto end{end_of_function(tokens, after, callable || is_function_type(tokens, i))};
            scope.end = end_before(end.past);
            if (end.body) { functions_.emplace_back(span_of(tokens[*end.body]).start, scope.end); }
        } else if (list || aggregate) {
            scope.end = end_before(end_of_braces(tokens, after));
        }
        if (aggregate) { bodies_.emplace_back(scope); }
        if (!list) { continue; }

        for (auto at{i + 2}; at < *list; ++at) {
            if (tokens[at].type != token_type_t::REGION) { continue; }
            const auto before{tokens[at - 1].type};
            const auto name{tokens[at].slice.substr(1)};
            if (before == token_type_t::LT || before == token_type_t::COMMA) {
                declares[at] = true;
                declared_.emplace_back<declared_region>(
                    {.name = name, .at = span_of(tokens[at]), .scope = scope});
            } else if (!declared_.empty()) {
                declared_.back().bounds.emplace_back(name);
            }
        }
    }

    for (usize i{0}; i < tokens.size(); ++i) {
        if (tokens[i].type != token_type_t::REGION || declares[i]) { continue; }
        const auto name{tokens[i].slice.substr(1)};
        const auto at{span_of(tokens[i])};
        if (name == "static" || name == "self") {
            reserved_.emplace_back<named>({name, at});
            continue;
        }
        // The list that starts last among those in force is the innermost
        stdx::option<declared_region&> nearest;
        for (auto& region : declared_) {
            if (region.name != name || !holds(region.scope, at.start)) { continue; }
            if (!nearest || nearest->scope.start < region.scope.start) { nearest.emplace(region); }
        }
        if (nearest) { nearest->uses.emplace_back(at); }
    }
}

auto region_table::declared_at(source_location target) const
    -> stdx::option<const declared_region&> {
    for (const auto& region : declared_) {
        const auto here{[&](const source_span& at) { return holds(at, target); }};
        if (here(region.at) || std::ranges::any_of(region.uses, here)) { return region; }
    }
    return stdx::none;
}

auto region_table::reserved_at(source_location target) const -> stdx::option<std::string_view> {
    const auto found{std::ranges::find_if(
        reserved_, [&](const named& region) { return holds(region.at, target); })};
    return found == reserved_.end() ? stdx::option<std::string_view>{} : found->name;
}

auto region_table::written_at(source_location target) const -> std::vector<source_span> {
    std::vector<source_span> out;
    if (const auto region{declared_at(target)}) {
        out.emplace_back(region->at);
        out.insert(out.end(), region->uses.begin(), region->uses.end());
        return out;
    }
    const auto name{reserved_at(target)};
    for (const auto& region : reserved_) {
        if (name && region.name == *name) { out.emplace_back(region.at); }
    }
    return out;
}

auto region_table::in_force(source_location target) const
    -> std::vector<gsl::not_null<const declared_region*>> {
    std::vector<gsl::not_null<const declared_region*>> out;
    for (const auto& region : declared_) {
        // The one being typed isn't there to be named yet
        const bool here{holds(region.at, target)};
        if (!here && holds(region.scope, target)) { out.emplace_back(&region); }
    }
    std::ranges::stable_sort(
        out, [](const auto& a, const auto& b) { return b->scope.start < a->scope.start; });
    return out;
}

auto region_table::among_fields(source_location target) const -> bool {
    const auto innermost{[&](const std::vector<source_span>& all) {
        stdx::option<source_location> start;
        for (const auto& span : all) {
            if (holds(span, target) && (!start || *start < span.start)) { start = span.start; }
        }
        return start;
    }};
    const auto body{innermost(bodies_)};
    const auto function{innermost(functions_)};
    return body && (!function || *function < *body);
}

auto region_table::rename_conflict(const declared_region& declared, std::string_view name) const
    -> stdx::option<std::string> {
    if (name == "static" || name == "self") {
        return fmt::format("'{} always stands for {}", name, reserved_region_doc(name));
    }
    for (const auto& other : declared_) {
        if (&other == &declared || other.name != name || !meet(other.scope, declared.scope)) {
            continue;
        }
        return fmt::format(
            "Region '{} is already declared on line {}", name, other.at.start.line + 1);
    }
    return stdx::none;
}

auto reserved_region_doc(std::string_view name) noexcept -> std::string_view {
    return name == "static" ? "what lives as long as the program" : "the memory a value owns";
}

auto region_rename_at(const mod::module_t& module, source_location target)
    -> stdx::result<stdx::option<region_rename>, std::string> {
    const region_table table{std::string_view{module.source}};
    if (const auto name{table.reserved_at(target)}) {
        return stdx::make_err<std::string>(fmt::format(
            "'{} always stands for {}, so it can't be renamed", *name, reserved_region_doc(*name)));
    }
    const auto region{table.declared_at(target)};
    if (!region) { return stdx::option<region_rename>{}; }
    region_rename out{.name     = std::string{region->name},
                      .origin   = region->at,
                      .declared = region->at.start,
                      .written  = table.written_at(target)};
    for (const auto& span : out.written) {
        if (holds(span, target)) { out.origin = span; }
    }
    ++out.origin.start.column;
    return stdx::option<region_rename>{std::move(out)};
}

auto region_rename_edits(const mod::module_t& module,
                         const region_rename& region,
                         std::string_view     new_name)
    -> stdx::result<std::vector<rename_edit>, std::string> {
    if (new_name.starts_with('\'')) { new_name.remove_prefix(1); }
    const bool starts{!new_name.empty() &&
                      (string_utils::is_alpha(new_name.front()) || new_name.front() == '_')};
    const bool rest{std::ranges::all_of(
        new_name, [](char c) { return string_utils::is_alnum(c) || c == '_'; })};
    if (!starts || !rest) {
        return stdx::make_err<std::string>(
            fmt::format("'{}' isn't a name a region can have", new_name));
    }
    const region_table table{std::string_view{module.source}};
    const auto         declared{table.declared_at(region.declared)};
    if (auto conflict{declared ? table.rename_conflict(*declared, new_name) : stdx::none}) {
        return stdx::make_err<std::string>(std::move(*conflict));
    }
    std::vector<rename_edit> edits;
    for (auto span : region.written) {
        ++span.start.column;
        edits.emplace_back<rename_edit>({.at = {module.path, span}, .text = std::string{new_name}});
    }
    return edits;
}

auto region_completions(const mod::module_t&      module,
                        source_location           target,
                        const completion_context& context) -> json {
    PROFILE_FUNCTION();
    const region_table table{std::string_view{module.source}};
    const json         replaced = range_of(context.replaced, module.source);
    auto               out      = json::array();
    const auto         add{[&](std::string_view name, std::string detail) {
        const auto label{fmt::format("'{}", name)};
        // In the order they are added, the innermost first
        out.push_back({
            {"label", label},
            {"kind", completion_kind::VARIABLE},
            {"detail", std::move(detail)},
            {"filterText", label},
            {"sortText", fmt::format("{:03}", out.size())},
            {"textEdit", {{"range", replaced}, {"newText", label}}},
        });
    }};

    std::vector<std::string_view> added;
    for (const auto& region : table.in_force(target)) {
        if (std::ranges::contains(added, region->name)) { continue; }
        added.emplace_back(region->name);
        add(region->name,
            region->bounds.empty()
                ? std::string{"region"}
                : fmt::format("region that outlives '{}", fmt::join(region->bounds, " and '")));
    }
    // A field's type and a bound may name it, and nothing else
    if (context.region_bound || table.among_fields(target)) {
        add("self", std::string{reserved_region_doc("self")});
    }
    add("static", std::string{reserved_region_doc("static")});
    return out;
}

auto region_highlights(const mod::module_t& module, source_location target) -> json {
    PROFILE_FUNCTION();
    const region_table table{std::string_view{module.source}};
    const auto         region{table.declared_at(target)};
    const auto         spans{table.written_at(target)};
    if (spans.empty()) { return nullptr; }
    auto out = json::array();
    for (const auto& span : spans) {
        const bool declares{region && region->at == span};
        out.push_back({{"range", range_of(span, module.source)},
                       {"kind", declares ? KIND_WRITE : KIND_READ}});
    }
    return out;
}

} // namespace ghoti::lsp
