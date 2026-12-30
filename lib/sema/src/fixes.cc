#include "sema/fixes.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/region.hh"
#include "ast/statement.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "support/diagnostic.hh"
#include "support/string_utils.hh"

namespace ghoti::sema {

namespace {

// Where text goes in without replacing any
[[nodiscard]] auto just_at(source_location at) -> source_span { return {at, at}; }

} // namespace

auto add_capture_edit(const ast::AST& tree, const ast::function_expr& fn, std::string_view entry)
    -> fix_edit {
    if (!fn.captures.empty()) {
        const auto& last{fn.captures.back()};
        const auto  end{last.init ? tree.end_location_of(ast::node_id{*last.init})
                                  : tree.end_location_of(ast::node_id{last.name})};
        return {.span = just_at(end), .replacement = fmt::format(", {}", entry)};
    }
    const auto body{tree.location_of(ast::node_id{*fn.body})};
    return {.span = just_at(body), .replacement = fmt::format("|{}| ", entry)};
}

auto copy_capture_edit(const ast::AST&             tree,
                       const ast::closure_capture& capture,
                       std::string_view            entry) -> fix_edit {
    // `&` is one column, `&mut ` and `move ` are five, and `move mut ` is nine
    const auto  name_at{tree.location_of(ast::node_id{capture.name})};
    const usize prefix{capture.how == ast::closure_capture::mode::SHARED       ? 1U
                       : capture.how == ast::closure_capture::mode::SHARED_MUT ? 5U
                       : capture.how == ast::closure_capture::mode::MOVE       ? 5U
                       : capture.how == ast::closure_capture::mode::MOVE_OWNED ? 9U
                                                                               : 0U};
    return {
        .span        = {{name_at.line, name_at.column - prefix},
                        tree.end_location_of(ast::node_id{capture.name})},
        .replacement = std::string{entry},
    };
}

auto closest_name(std::string_view name, gsl::span<const std::string_view> candidates)
    -> stdx::option<std::string_view> {
    // A short name is one edit from too many others for a guess to mean much
    constexpr usize SHORT_NAME{2};
    constexpr usize MEDIUM_NAME{4};
    const usize     limit{name.size() <= SHORT_NAME ? 0U : name.size() <= MEDIUM_NAME ? 1U : 2U};

    stdx::option<std::string_view> best;
    usize                          best_distance{limit + 1};
    for (const auto candidate : candidates) {
        if (candidate == name || candidate.empty()) { continue; }
        const auto distance{string_utils::edit_distance(name, candidate)};
        if (distance < best_distance) {
            best_distance = distance;
            best          = candidate;
        }
    }
    return best;
}

auto spelling_help_for(std::string_view                  name,
                       source_span                       written,
                       gsl::span<const std::string_view> candidates) -> spelling_help {
    const auto meant{closest_name(name, candidates)};
    if (!meant) { return {}; }
    spelling_help help;
    help.note.emplace(fmt::format("did you mean '{}'?", *meant), stdx::none);
    help.fixes.emplace_back<diagnostic_fix>({
        .title = fmt::format("Change it to '{}'", *meant),
        .edits = {{.span = written, .replacement = std::string{*meant}}},
    });
    return help;
}

auto name_span_of(const ast::AST& tree, ast::node_id node) -> source_span {
    const auto named{[&] -> ast::node_id {
        if (const auto dot{tree.get_as_opt<ast::dot_expr>(node)}) {
            return ast::node_id{dot->member};
        }
        if (const auto implicit{tree.get_as_opt<ast::implicit_access_expr>(node)}) {
            return ast::node_id{implicit->member};
        }
        return node;
    }()};
    return {tree.location_of(named), tree.end_location_of(named)};
}

auto names_visible_at(const mod::module_t& m, source_location at) -> std::vector<std::string_view> {
    std::vector<std::string_view> names;
    const index::symbol_table     symbols{m};
    for (const auto s : symbols.visible_at(m, at)) {
        names.emplace_back(m.ast.get_as<ast::identifier_expr>(s->name).name);
    }
    // A module's own declarations are in scope everywhere in it, whatever order they're in
    for (const auto root : m.ast.get_roots()) {
        if (const auto decl{m.ast.get_as_opt<ast::decl_stmt>(root)}) {
            if (const auto name{m.ast.get_as_opt<ast::identifier_expr>(decl->name)}) {
                names.emplace_back(name->name);
            }
        } else if (const auto import_node{m.ast.get_as_opt<ast::import_stmt>(root)}) {
            if (const auto named{import_node->get_name(m.ast)}) {
                names.emplace_back(named->second);
            }
        }
    }
    return names;
}

auto mutable_fix(const mod::module_t& m, std::string_view name, source_location at)
    -> stdx::option<diagnostic_fix> {
    constexpr std::string_view LET{"let"};
    const index::symbol_table  symbols{m};
    for (const auto s : symbols.visible_at(m, at)) {
        if (m.ast.get_as<ast::identifier_expr>(s->name).name != name) { continue; }
        const auto decl{s->decl ? m.ast.get_as_opt<ast::decl_stmt>(*s->decl) : stdx::none};
        if (!decl || !decl->has_modifier(ast::decl_modifiers::LET) ||
            decl->has_modifier(ast::decl_modifiers::MUT)) {
            return stdx::none;
        }

        // `mut` follows the `let` the declaration starts with, which a destructuring doesn't have
        const auto        start{m.ast.location_of(*s->decl)};
        const source_span keyword{start, {start.line, start.column + LET.size()}};
        if (m.source_between(keyword.start, keyword.end) != LET) { return stdx::none; }
        return diagnostic_fix{
            .title         = fmt::format("Make '{}' a 'let mut'", name),
            .edits         = {{.span = {keyword.end, keyword.end}, .replacement = " mut"}},
            .applicability = fix_applicability::MACHINE,
        };
    }
    return stdx::none;
}

namespace {

constexpr std::string_view INDENT{"    "};

// Where a line goes to be the last inside the braces `node` ends with, and how far it's indented
struct last_line {
    source_location at;
    std::string     indent;
    bool            own_line; // Whether the closing brace starts its line
};

[[nodiscard]] auto last_line_of(const mod::module_t& m, ast::node_id node)
    -> stdx::option<last_line> {
    const auto end{m.ast.end_location_of(node)};
    if (end.column == 0) { return stdx::none; }
    const source_location brace{end.line, end.column - 1};
    const auto            line{m.source.line_text(brace.line)};
    if (!line || brace.column >= line->size() || (*line)[brace.column] != '}') {
        return stdx::none;
    }

    const auto before{line->substr(0, brace.column)};
    const bool own_line{before.find_first_not_of(" \t") == std::string_view::npos};
    const auto opener{m.source.line_text(m.ast.location_of(node).line).value_or("")};
    const auto outer{opener.substr(0, std::min(opener.find_first_not_of(" \t"), opener.size()))};
    return last_line{
        .at       = own_line ? source_location{brace.line, 0} : brace,
        .indent   = fmt::format("{}{}", own_line ? before : outer, INDENT),
        .own_line = own_line,
    };
}

// `lines` as the last ones inside `node`'s braces
[[nodiscard]] auto appended_edit(const last_line& into, gsl::span<const std::string> lines)
    -> fix_edit {
    std::string text{into.own_line ? "" : "\n"};
    for (const auto& line : lines) { text += fmt::format("{}{}\n", into.indent, line); }
    if (!into.own_line) { text += into.indent.substr(0, into.indent.size() - INDENT.size()); }
    return {.span = {into.at, into.at}, .replacement = std::move(text)};
}

} // namespace

auto append_lines_edit(const mod::module_t&         m,
                       ast::node_id                 node,
                       gsl::span<const std::string> lines) -> stdx::option<fix_edit> {
    return last_line_of(m, node).transform(
        [&](const last_line& into) { return appended_edit(into, lines); });
}

auto import_edit(const mod::module_t& m, std::string_view statement) -> fix_edit {
    usize line{0};
    for (const auto root : m.ast.get_roots()) {
        if (m.ast.get_as_opt<ast::import_stmt>(root)) {
            line = std::max(line, m.ast.end_location_of(root).line + 1);
        }
    }
    const source_location at{line, 0};
    return {.span = {at, at}, .replacement = fmt::format("{}\n", statement)};
}

auto missing_arms_fix(const mod::module_t&         m,
                      ast::node_id                 node,
                      gsl::span<const std::string> missing) -> stdx::option<diagnostic_fix> {
    const auto match{m.ast.get_as_opt<ast::match_expr>(node)};
    const auto into{match ? last_line_of(m, node) : stdx::none};
    if (!into || missing.empty()) { return stdx::none; }

    std::vector<std::string> arms;
    for (const auto& pattern : missing) {
        arms.emplace_back(fmt::format("{} => unreachable,", pattern));
    }
    diagnostic_fix fix{.title = "Add the missing arms", .edits = {}};
    // The arm before them needs the `,` it may have left off as the last
    const auto before{m.source.offset_of(into->at)};
    const auto text{std::string_view{m.source}.substr(0, before)};
    const auto last{text.find_last_not_of(" \t\r\n")};
    if (last != std::string_view::npos && text[last] != ',' && text[last] != '{') {
        const auto after{m.source.location_of(last + 1)};
        fix.edits.emplace_back<fix_edit>({.span = {after, after}, .replacement = ","});
    }
    fix.edits.emplace_back(appended_edit(*into, arms));
    return fix;
}

auto impl_stub_fix(const mod::module_t& m,
                   ast::node_id         block,
                   const mod::module_t& declared,
                   std::string_view     method) -> stdx::option<diagnostic_fix> {
    const auto into{m.ast.get_as_opt<ast::impl_stmt>(block) ? last_line_of(m, block) : stdx::none};
    if (!into) { return stdx::none; }

    // The method as its interface declares it, which is ambiguous when two interfaces have one
    stdx::option<std::string> header;
    for (const auto id : declared.ast.nodes_of<ast::interface_expr>()) {
        for (const auto& candidate : declared.ast.get_as<ast::interface_expr>(id).methods) {
            const auto name{declared.ast.get_as_opt<ast::identifier_expr>(candidate.name)};
            const auto fn{declared.ast.get_as_opt<ast::function_expr>(candidate.signature)};
            if (!name || !fn || name->name != method) { continue; }
            if (header) { return stdx::none; }
            const auto start{declared.ast.location_of(ast::node_id{candidate.name})};
            const auto line{declared.source.line_text(start.line).value_or("")};
            const auto first{std::min(line.find_first_not_of(" \t"), line.size())};
            header = std::string{declared.source_between(
                {start.line, first}, declared.ast.end_location_of(fn->explicit_return_type))};
        }
    }
    if (!header) { return stdx::none; }

    const std::vector<std::string> lines{
        fmt::format("{} {{", *header), fmt::format("{}unreachable;", INDENT), "};"};
    return diagnostic_fix{.title = fmt::format("Implement '{}'", method),
                          .edits = {appended_edit(*into, lines)}};
}

namespace {

// Where the statement that declares `name` starts, which a pattern may put lines above it
[[nodiscard]] auto declared_from(const mod::module_t& owner, ast::node_id name) -> source_location {
    const auto& tree{owner.ast};
    const auto  at{tree.location_of(name)};
    const auto  covers{[&](ast::node_id id) {
        return tree.location_of(id) <= at && at < tree.end_location_of(id);
    }};
    // Only a name that a pattern takes is declared elsewhere, and not one in what it takes apart
    auto decls{tree.nodes_of<ast::decl_stmt>()};
    if (std::ranges::none_of(decls, [&](ast::node_id id) {
            const auto& decl{tree.get_as<ast::decl_stmt>(id)};
            const auto  step{decl.value ? tree.get_as_opt<ast::dot_expr>(*decl.value) : stdx::none};
            return step && step->is_destructured && tree.location_of(decl.name) == at;
        })) {
        return at;
    }
    for (const auto id : tree.nodes_of<ast::import_stmt>()) {
        if (tree.get_as<ast::import_stmt>(id).taken && covers(id)) { return tree.location_of(id); }
    }
    for (const auto id : decls) {
        const auto& decl{tree.get_as<ast::decl_stmt>(id)};
        const auto  hidden{tree.get_as_opt<ast::identifier_expr>(decl.name)};
        if (hidden && hidden->name.starts_with(ast::DESTRUCTURED_PREFIX) && covers(id)) {
            return tree.location_of(id);
        }
    }
    return at;
}

} // namespace

auto public_fix(const mod::module_t& owner,
                ast::node_id         name,
                std::string_view     spelled,
                ast::access_level    level) -> stdx::option<diagnostic_fix> {
    // `pub` leads the line's declaration, which starts at its first word
    const auto at{declared_from(owner, name)};
    const auto line{owner.source.line_text(at.line)};
    if (!line) { return stdx::none; }
    const auto first{line->find_first_not_of(" \t")};
    // An attribute list before it leaves nothing that says where it goes on
    if (first == std::string_view::npos || line->substr(first).starts_with("pub ") ||
        line->substr(first).starts_with("@[")) {
        return stdx::none;
    }
    const source_location start{at.line, first};
    // A `pub(mod)` that isn't enough is written over
    const auto  head{line->substr(first)};
    const auto  closed{head.starts_with("pub(") ? head.find(") ") : std::string_view::npos};
    const usize taken{closed == std::string_view::npos ? 0 : closed + 2};
    const auto  prefix{ast::access_prefix(level)};
    return diagnostic_fix{
        .title = fmt::format("Make '{}' {}", spelled, prefix.substr(0, prefix.size() - 1)),
        .edits = {{.span        = {start, {at.line, first + taken}},
                   .replacement = std::string{prefix},
                   .file        = owner.path}},
    };
}

auto derive_fix(const mod::module_t& owner, ast::node_id decl, std::string_view spelled)
    -> stdx::option<diagnostic_fix> {
    const auto written{owner.ast.get_as_opt<ast::decl_stmt>(decl)};
    if (!written) { return stdx::none; }
    const auto title{fmt::format("Derive '{}'", spelled)};

    // A written list takes one more entry after its last
    if (written->attributes) {
        if (const auto derive{written->attributes->find(ast::attribute_kind::DERIVE)};
            derive && !derive->args.empty()) {
            const auto end{owner.ast.end_location_of(derive->args.back())};
            return diagnostic_fix{
                .title = title,
                .edits = {{.span        = {end, end},
                           .replacement = fmt::format(", {}", spelled),
                           .file        = owner.path}},
            };
        }
    }

    // Otherwise a list leads the line the declaration's name is on
    const auto at{owner.ast.location_of(ast::node_id{written->name})};
    const auto line{owner.source.line_text(at.line)};
    if (!line) { return stdx::none; }
    const auto first{line->find_first_not_of(" \t")};
    if (first == std::string_view::npos) { return stdx::none; }
    const source_location start{at.line, first};
    return diagnostic_fix{
        .title = title,
        .edits = {{.span        = {start, start},
                   .replacement = fmt::format("@[derive({})] ", spelled),
                   .file        = owner.path}},
    };
}

auto bound_fix(const mod::module_t& m, source_span bound, std::string_view needed)
    -> stdx::option<diagnostic_fix> {
    const auto holds{[&](source_span outer) {
        const auto before{[](source_location a, source_location b) {
            return a.line < b.line || (a.line == b.line && a.column <= b.column);
        }};
        return before(outer.start, bound.start) && before(bound.end, outer.end);
    }};
    for (const auto id : m.ast.nodes_of<ast::function_expr>()) {
        for (const auto& item : m.ast.get_as<ast::function_expr>(id).where_clause) {
            if (!item.subject || item.interfaces.empty()) { continue; }
            const source_span written{m.ast.location_of(*item.subject),
                                      m.ast.end_location_of(item.interfaces.back())};
            if (!holds(written)) { continue; }
            return diagnostic_fix{
                .title = fmt::format("Bound it by '{}' too", needed),
                .edits = {{.span        = {written.end, written.end},
                           .replacement = fmt::format(" + {}", needed)}},
            };
        }
    }
    return stdx::none;
}

auto region_bound_fix(const mod::module_t&                m,
                      const std::vector<ast::where_item>& items,
                      const ast::where_item&              item,
                      const ast::region_param&            param) -> stdx::option<diagnostic_fix> {
    source_span written{item.region->at, item.regions.back().span().end};
    if (written.start.line != written.end.line) { return stdx::none; }
    const auto line{written.start.line};
    const auto before{stdx::string::trim_right(m.source_between({line, 0}, written.start))};

    // What parts the item from its neighbour, or from the signature, goes with it
    if (&item != &items.back()) {
        constexpr usize LONGEST_GAP{8};
        const auto after{m.source_between(written.end, {line, written.end.column + LONGEST_GAP})};
        if (!after.starts_with(',')) { return stdx::none; }
        written.end.column += std::min(after.find_first_not_of(' ', 1), after.size());
    } else {
        const std::string_view separator{items.size() == 1 ? "where" : ","};
        if (!before.ends_with(separator)) { return stdx::none; }
        written.start.column =
            stdx::string::trim_right(before.substr(0, before.size() - separator.size())).size();
    }

    std::string bounds;
    for (const auto& region : item.regions) {
        const bool first{bounds.empty() && param.bounds.empty()};
        bounds += fmt::format("{}'{}", first ? ": " : " + ", region.name);
    }
    const auto end{param.bounds.empty() ? param.region.span().end : param.bounds.back().span().end};
    return diagnostic_fix{
        .title         = "Move the bound into the list",
        .edits         = {{.span = just_at(end), .replacement = std::move(bounds)},
                          {.span = written, .replacement = {}}},
        .applicability = fix_applicability::MACHINE,
    };
}

namespace {

// Just after what `site` borrows with, where its region goes
[[nodiscard]] auto region_goes_at(const mod::module_t& m, const region_site& site)
    -> stdx::option<source_location> {
    const auto& [start, end]{site.span};
    if (site.what == region_site::kind::NAMED) { return end; }
    if (start.line != end.line) { return stdx::none; }
    if (site.what == region_site::kind::SLICE) {
        const auto close{m.source_between(start, end).find(']')};
        if (close == std::string_view::npos) { return stdx::none; }
        return source_location{start.line, start.column + close + 1};
    }
    // The `&` may come before what the site spans, as it does for `self`
    const auto before{m.source_between({start.line, 0}, {start.line, start.column + 1})};
    const auto at{before.rfind('&')};
    if (at == std::string_view::npos) { return stdx::none; }
    return source_location{start.line, at + 1};
}

// Where what the outer `dyn` of `type` names starts, past any `&'r mut` before the keyword
[[nodiscard]] auto named_by_dyn(std::string_view type) -> stdx::opt_size {
    constexpr std::string_view KEYWORD{"dyn"};
    constexpr std::string_view SPACES{" \t"};
    for (auto at{type.find(KEYWORD)}; at != std::string_view::npos;
         at = type.find(KEYWORD, at + 1)) {
        // `&'dyn T` names a region
        const bool starts{at == 0 || type[at - 1] == '&' || SPACES.contains(type[at - 1])};
        const auto after{type.find_first_not_of(SPACES, at + KEYWORD.size())};
        if (starts && after != std::string_view::npos && after > at + KEYWORD.size()) {
            return after;
        }
    }
    return stdx::none;
}

} // namespace

auto name_region_fix(const mod::module_t&         m,
                     gsl::span<const region_site> sites,
                     std::string_view             name,
                     stdx::option<region_list>    list) -> stdx::option<diagnostic_fix> {
    std::vector<fix_edit> edits;
    if (list && !list->declared.empty()) {
        const auto& last{list->declared.back()};
        const auto  end{(last.bounds.empty() ? last.region : last.bounds.back()).span().end};
        edits.emplace_back<fix_edit>(
            {.span = just_at(end), .replacement = fmt::format(", '{}", name)});
    } else if (list) {
        // A keyword's line holds what may come before it, as in `packed struct` or `async fn`
        constexpr usize LONGEST_PREFIX{32};
        const auto&     start{list->start};
        const auto written{m.source_between(start, {start.line, start.column + LONGEST_PREFIX})};
        const auto at{written.find(list->keyword)};
        if (at == std::string_view::npos) { return stdx::none; }
        const source_location after{start.line, start.column + at + list->keyword.size()};
        edits.emplace_back<fix_edit>(
            {.span = just_at(after), .replacement = fmt::format("<'{}>", name)});
    }
    for (const auto& site : sites) {
        if (site.what == region_site::kind::OBJECT) {
            // `dyn I` becomes `dyn (I + 'r)`
            const auto& [start, end]{site.span};
            if (start.line != end.line) { return stdx::none; }
            const auto at{named_by_dyn(m.source_between(start, end))};
            if (!at) { return stdx::none; }
            edits.emplace_back<fix_edit>(
                {.span = just_at({start.line, start.column + *at}), .replacement = "("});
            edits.emplace_back<fix_edit>(
                {.span = just_at(end), .replacement = fmt::format(" + '{})", name)});
            continue;
        }
        const auto at{region_goes_at(m, site)};
        if (!at) { return stdx::none; }
        const bool named{site.what == region_site::kind::NAMED};
        edits.emplace_back<fix_edit>(
            {.span        = just_at(*at),
             .replacement = named ? fmt::format("<'{}>", name) : fmt::format("'{} ", name)});
    }
    return diagnostic_fix{
        .title = fmt::format("Give {} the region `'{}`", sites.size() == 1 ? "it" : "both", name),
        .edits = std::move(edits)};
}

auto outlives_fix(const ast::region_param& param, std::string_view shorter) -> diagnostic_fix {
    const bool bare{param.bounds.empty()};
    const auto end{(bare ? param.region : param.bounds.back()).span().end};
    return {.title = fmt::format("Declare that `'{}` outlives `'{}`", param.region.name, shorter),
            .edits = {{.span        = just_at(end),
                       .replacement = fmt::format("{}'{}", bare ? ": " : " + ", shorter)}}};
}

auto unused_result_fixes(const mod::module_t& m, source_span value, bool unwrappable)
    -> std::vector<diagnostic_fix> {
    // A statement's span takes in its `;`, which an unwrap goes before
    const auto start{value.start};
    auto       end{value.end};
    if (end.column > 0 && m.source_between({end.line, end.column - 1}, end) == ";") {
        --end.column;
    }

    std::vector<diagnostic_fix> fixes;
    if (unwrappable) {
        fixes.emplace_back<diagnostic_fix>({.title = "Pass its failure on with '?'",
                                            .edits = {{.span = {end, end}, .replacement = "?"}}});
        fixes.emplace_back<diagnostic_fix>({.title = "Panic on its failure with '!'",
                                            .edits = {{.span = {end, end}, .replacement = "!"}}});
    }
    fixes.emplace_back<diagnostic_fix>(
        {.title = "Discard it with '_ ='",
         .edits = {{.span = {start, start}, .replacement = "_ = "}}});
    return fixes;
}

} // namespace ghoti::sema
