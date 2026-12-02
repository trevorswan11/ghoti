#include "driver/cmd/lsp/completion.hh"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/keywords.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

auto completion_kind_of(const mod::module_t& module, const ast::decl_stmt& decl)
    -> completion_kind {
    if (decl.value) {
        if (module.ast.get_as_opt<ast::function_expr>(*decl.value)) {
            return completion_kind::FUNCTION;
        }
        if (module.ast.get_as_opt<ast::enum_expr>(*decl.value)) { return completion_kind::ENUM; }
        if (module.ast.get_as_opt<ast::struct_expr>(*decl.value) ||
            module.ast.get_as_opt<ast::union_expr>(*decl.value)) {
            return completion_kind::STRUCT;
        }
    }
    return decl.has_modifier(ast::decl_modifiers::MUT) ? completion_kind::VARIABLE
                                                       : completion_kind::CONSTANT;
}

auto at_or_before(source_location a, source_location b) -> bool {
    return a.line < b.line || (a.line == b.line && a.column <= b.column);
}

// source_span is half-open [start, end)
auto contains(source_span span, source_location point) -> bool {
    return at_or_before(span.start, point) &&
           (point.line < span.end.line ||
            (point.line == span.end.line && point.column < span.end.column));
}

// Every declared name that's in scope at `target`
auto local_scope_completions(const mod::module_t& module, source_location target)
    -> nlohmann::json {
    auto out = nlohmann::json::array();

    stdx::option<source_span> enclosing;
    for (const auto root_id : module.ast) {
        const source_span span{module.ast.location_of(root_id),
                               module.ast.end_location_of(root_id)};
        if (contains(span, target)) {
            enclosing = span;
            break;
        }
    }
    if (!enclosing) { return out; }

    for (const auto id : module.identifier_positions) {
        if (module.get_identifier_definition(id)) { continue; } // a reference, not a declaration
        const auto start{module.ast.location_of(id)};
        if (!contains(*enclosing, start) || !at_or_before(start, target)) { continue; }

        const auto ident{module.ast.get_as_opt<ast::identifier_expr>(id)};
        if (!ident) { continue; }
        out.push_back({
            {"label", std::string{ident->name}},
            {"kind", completion_kind::VARIABLE},
        });
    }

    return out;
}

[[nodiscard]] auto is_word_char(char c) -> bool {
    return std::isalnum(static_cast<u8>(c)) != 0 || c == '_';
}

// Byte offset of a zero-based line and column, clamped to the end of that line
[[nodiscard]] auto offset_of(std::string_view source, source_location target) -> usize {
    usize offset{0};
    for (usize line{0}; line < target.line; ++line) {
        const auto newline{source.find('\n', offset)};
        if (newline == std::string_view::npos) { return source.size(); }
        offset = newline + 1;
    }
    const auto line_end{std::min(source.find('\n', offset), source.size())};
    return std::min(offset + target.column, line_end);
}

[[nodiscard]] auto attribute_completions(const attribute_context& context) -> nlohmann::json {
    auto out = nlohmann::json::array();
    if (context.in_args_of) {
        if (!context.after_dot) { return out; }
        for (const auto variant : ast::attribute_enum_variants(*context.in_args_of)) {
            out.push_back({{"label", std::string{variant}}, {"kind", completion_kind::MEMBER}});
        }
        return out;
    }
    for (const auto& spec : ast::all_attribute_specs()) {
        out.push_back({
            {"label", std::string{spec.name}},
            {"kind", completion_kind::PROPERTY},
            {"detail", std::string{spec.signature}},
            {"documentation", std::string{spec.doc}},
        });
    }
    return out;
}

} // namespace

auto attribute_context_at(std::string_view source, source_location target)
    -> stdx::option<attribute_context> {
    const auto cursor{offset_of(source, target)};

    // The word under the cursor extends both ways, so hover sees all of it
    usize word_start{cursor};
    while (word_start > 0 && is_word_char(source[word_start - 1])) { --word_start; }
    usize word_end{cursor};
    while (word_end < source.size() && is_word_char(source[word_end])) { ++word_end; }

    const auto open{source.rfind("@[", word_start)};
    if (open == std::string_view::npos) { return stdx::none; }

    // Replay the list up to the word, skipping strings, to see what is still open
    usize                             depth{0}, last_name_start{0}, last_name_end{0};
    stdx::option<ast::attribute_kind> in_args_of;
    for (usize i{open + 2}; i < word_start; ++i) {
        const auto c{source[i]};
        if (c == '"') {
            for (++i; i < word_start && source[i] != '"'; ++i) {
                if (source[i] == '\\') { ++i; }
            }
            continue;
        }
        if (c == ']' && depth == 0) { return stdx::none; }
        if (c == ';' || c == '{' || c == '}') { return stdx::none; }
        if (c == '(') {
            if (depth++ == 0) {
                const auto name{
                    stdx::string::substr(source, last_name_start, last_name_end - last_name_start)};
                const auto spec{ast::attribute_spec_of(name)};
                in_args_of = spec ? stdx::option<ast::attribute_kind>{spec->kind} : stdx::none;
            }
        } else if (c == ')') {
            if (depth > 0 && --depth == 0) { in_args_of = stdx::none; }
        } else if (is_word_char(c) && (i == 0 || !is_word_char(source[i - 1]))) {
            last_name_start = i;
            last_name_end   = i;
            while (last_name_end < word_start && is_word_char(source[last_name_end])) {
                ++last_name_end;
            }
        }
    }

    return attribute_context{
        .in_args_of = depth > 0 ? in_args_of : stdx::none,
        .word       = stdx::string::substr(source, word_start, word_end - word_start),
        .after_dot  = word_start > 0 && source[word_start - 1] == '.',
    };
}

namespace {

using type_ref = stdx::option<const sema::type&>;

// A pattern position's type with any reference looked through, as patterns look through one
[[nodiscard]] auto matched_type(const sema::type& type) -> type_ref {
    if (const auto ref{type.get_data().as_opt<sema::types::reference>()}) {
        return type_ref{ref->underlying};
    }
    return type_ref{type};
}

// The name an entry of `.{ ... }` gives, none for a positional one
[[nodiscard]] auto entry_name(const ast::AST& tree, const ast::initializer_expr::initializer& entry)
    -> stdx::option<std::string_view> {
    if (!entry.member) { return stdx::none; }
    const auto& implicit{tree.get_as<ast::implicit_access_expr>(*entry.member)};
    return tree.get_as<ast::identifier_expr>(implicit.member).name;
}

// The type of the field `name` of a struct or union, looked through
template <typename Aggregate>
[[nodiscard]] auto field_type(const Aggregate& aggregate, std::string_view name) -> type_ref {
    const auto field{std::ranges::find(aggregate.field_names, name)};
    if (field == aggregate.field_names.end()) { return stdx::none; }
    return matched_type(
        aggregate.type_at(static_cast<usize>(field - aggregate.field_names.begin())));
}

// Walks a match's pattern from its values down to the part written at `target`
class pattern_walk {
  public:
    pattern_walk(const mod::module_t& module, source_location target)
        : module_{module}, tree_{module.ast}, target_{target} {}

    // What the pattern written at `target` matches, if it's inside a match's pattern
    [[nodiscard]] auto type_at() const -> type_ref {
        for (const auto id : tree_.nodes_of<ast::match_expr>()) {
            const auto& match{tree_.get_as<ast::match_expr>(id)};
            for (const auto& arm : match.arms) {
                for (const auto p : arm.patterns) {
                    if (holds(ast::node_id{p})) { return walk(match, ast::node_id{p}); }
                }
            }
        }
        return stdx::none;
    }

  private:
    [[nodiscard]] auto holds(ast::node_id id) const -> bool {
        return at_or_before(tree_.location_of(id), target_) &&
               at_or_before(target_, tree_.end_location_of(id));
    }

    [[nodiscard]] auto type_of(ast::node_id id) const -> type_ref {
        const auto known{module_.get_sema_type_opt(id)};
        if (!known) { return stdx::none; }
        return matched_type(*known);
    }

    [[nodiscard]] auto walk(const ast::match_expr& match, ast::node_id pattern) const -> type_ref {
        // A match on several values has no type until a pattern picks one of them
        const auto listed{tree_.get_as_opt<ast::initializer_expr>(ast::node_id{match.matcher})};
        const auto values{listed && !listed->object_type && !listed->initializers.empty()
                              ? stdx::option<const ast::initializer_expr&>{*listed}
                              : stdx::none};
        type_ref   type{values ? stdx::none : type_of(ast::node_id{match.matcher})};
        // Only the outermost pattern lists the values
        bool         listing{values.has_value()};
        ast::node_id at{pattern};
        while (true) {
            if (const auto bound{tree_.get_as_opt<ast::bound_pattern_expr>(at)}) {
                at = ast::node_id{bound->pattern};
            } else if (const auto through{tree_.get_as_opt<ast::reference_expr>(at)}) {
                at = ast::node_id{through->rhs};
            } else if (const auto init{tree_.get_as_opt<ast::initializer_expr>(at)}) {
                const auto [entry, element]{entry_at(*init, listing ? values : stdx::none, type)};
                if (!entry) { return element; }
                at      = *entry;
                type    = element;
                listing = false;
            } else if (const auto call{tree_.get_as_opt<ast::call_expr>(at)}; call && !listing) {
                const auto payload{payload_at(*call, type)};
                if (!payload) { return type; }
                at   = payload->first;
                type = payload->second;
            } else {
                return listing ? stdx::none : type;
            }
        }
    }

    // The entry of `.{ ... }` holding the target, and the type it matches. With no entry
    // holding it, the type of the gap the target is in
    [[nodiscard]] auto entry_at(const ast::initializer_expr&               init,
                                stdx::option<const ast::initializer_expr&> values,
                                type_ref                                   type) const
        -> std::pair<stdx::option<ast::node_id>, type_ref> {
        const auto& entries{init.initializers};
        usize       index{0};
        while (index < entries.size() && !holds(ast::node_id{entries[index].value}) &&
               at_or_before(tree_.end_location_of(ast::node_id{entries[index].value}), target_)) {
            ++index;
        }
        const bool inside{index < entries.size() && holds(ast::node_id{entries[index].value})};
        const auto name{inside ? entry_name(tree_, entries[index]) : stdx::none};
        const auto entry{inside ? stdx::option<ast::node_id>{ast::node_id{entries[index].value}}
                                : stdx::none};

        // One of the values a match lists, by name or by place
        if (values) {
            for (usize i{0}; i < values->initializers.size(); ++i) {
                const auto& value{values->initializers[i]};
                if (name ? entry_name(tree_, value) == name : i == index) {
                    return {entry, type_of(ast::node_id{value.value})};
                }
            }
            return {stdx::none, stdx::none};
        }

        // An array's element, or a struct's field
        if (!type) { return {stdx::none, stdx::none}; }
        if (const auto arr{type->get_data().as_opt<sema::types::array>()}) {
            return {entry, matched_type(arr->underlying)};
        }
        if (const auto st{type->get_data().as_opt<sema::types::struct_t>()}; st && name) {
            return {entry, field_type(*st, *name)};
        }
        return {stdx::none, stdx::none};
    }

    // The payload pattern of `.name(p)` holding the target, and the type it matches
    [[nodiscard]] auto payload_at(const ast::call_expr& call, type_ref type) const
        -> stdx::option<std::pair<ast::node_id, type_ref>> {
        const auto ut{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
        if (!ut) { return stdx::none; }

        const ast::node_id             callee{call.function};
        stdx::option<std::string_view> variant;
        if (const auto implicit{tree_.get_as_opt<ast::implicit_access_expr>(callee)}) {
            variant = tree_.get_as<ast::identifier_expr>(implicit->member).name;
        } else if (const auto dot{tree_.get_as_opt<ast::dot_expr>(callee)}) {
            variant = tree_.get_as<ast::identifier_expr>(dot->member).name;
        }
        if (!variant) { return stdx::none; }

        for (const auto& arg : call.arguments) {
            const auto value{arg.as_opt<ast::expr_handle>()};
            if (value && holds(ast::node_id{*value})) {
                return std::pair{ast::node_id{*value}, field_type(*ut, *variant)};
            }
        }
        return stdx::none;
    }

    const mod::module_t& module_;
    const ast::AST&      tree_;
    source_location      target_;
};

// After a `.` in a match pattern, the variants of the union or enum written there, else null
[[nodiscard]] auto pattern_completions(const mod::module_t& module, source_location target)
    -> nlohmann::json {
    const std::string_view source{module.source};
    auto                   word{offset_of(source, target)};
    while (word > 0 && is_word_char(source[word - 1])) { --word; }
    if (word == 0 || source[word - 1] != '.') { return nullptr; }

    const auto type{pattern_walk{module, target}.type_at()};
    if (!type) { return nullptr; }
    gsl::span<const std::string_view> names;
    if (const auto ut{type->get_data().as_opt<sema::types::union_t>()}) {
        names = ut->field_names;
    } else if (const auto et{type->get_data().as_opt<sema::types::enum_t>()}) {
        names = et->variant_names;
    } else {
        return nullptr;
    }

    auto out = nlohmann::json::array();
    for (const auto name : names) {
        out.push_back({{"label", std::string{name}}, {"kind", completion_kind::MEMBER}});
    }
    return out;
}

} // namespace

// Whether `target` is inside a closure's capture clause, which only names enclosing locals
[[nodiscard]] auto in_capture_clause(const mod::module_t& module, source_location target) -> bool {
    const auto& tree{module.ast};
    return std::ranges::any_of(tree.nodes_of<ast::function_expr>(), [&](ast::node_id id) {
        const auto& fn{tree.get_as<ast::function_expr>(id)};
        if (fn.captures.empty() || !fn.body) { return false; }
        const auto first{tree.location_of(ast::node_id{fn.captures.front().name})};
        const auto body{tree.location_of(ast::node_id{*fn.body})};
        return at_or_before(source_location{first.line, first.column > 5 ? first.column - 5 : 0},
                            target) &&
               !at_or_before(body, target);
    });
}

auto completion_items(const mod::module_t& module, source_location target) -> nlohmann::json {
    if (const auto context{attribute_context_at(std::string_view{module.source}, target)}) {
        return attribute_completions(*context);
    }
    if (in_capture_clause(module, target)) { return local_scope_completions(module, target); }
    if (auto variants = pattern_completions(module, target); !variants.is_null()) {
        return variants;
    }

    auto out = nlohmann::json::array();

    for (const auto& keyword : syntax::ALL_KEYWORDS) {
        out.push_back({
            {"label", std::string{keyword.name}},
            {"kind", completion_kind::KEYWORD},
        });
    }

    for (const auto& builtin : syntax::ALL_BUILTINS) {
        out.push_back({
            {"label", std::string{builtin.name}},
            {"kind", completion_kind::FUNCTION},
        });
    }
    for (const auto& form : syntax::builtins::SPECIAL_FORMS) {
        out.push_back({
            {"label", std::string{form.name}},
            {"kind", completion_kind::FUNCTION},
        });
    }

    for (const auto root_id : module.ast) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root_id)};
        if (!decl || decl->is_synthesized) { continue; }
        const auto name_ident{module.ast.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name_ident) { continue; }
        out.push_back({
            {"label", std::string{name_ident->name}},
            {"kind", std::to_underlying(completion_kind_of(module, *decl))},
        });
    }

    for (auto& item : local_scope_completions(module, target)) { out.push_back(std::move(item)); }
    return out;
}

} // namespace ghoti::lsp
