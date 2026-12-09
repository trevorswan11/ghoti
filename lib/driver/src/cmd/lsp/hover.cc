#include "driver/cmd/lsp/hover.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/declaration.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/side_tables.hh"
#include "compiler/sema/std_names.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/symbol_record.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

[[nodiscard]] auto markdown_hover(std::string value) -> json {
    return json{{"contents", {{"kind", "markdown"}, {"value", std::move(value)}}}};
}

// The `///` doc for whatever `id` resolves to (following go-to-definition across modules),
// falling back to an imported module's `//!` doc when `id` is an import alias.
auto doc_comment_for(const mod::module_t&                         entry,
                     const sema::index::occurrence&               name,
                     const stdx::option<sema::index::symbol_ref>& symbol,
                     stdx::option<sema::type&> type) -> stdx::option<std::string> {
    const auto lookup{[&](const mod::module_t& mod, source_span span) -> stdx::option<std::string> {
        if (const auto doc{mod.ast.doc_for(span)}) { return std::string{*doc}; }
        return stdx::none;
    }};

    const bool declares{symbol && symbol->owner.get() == &entry &&
                        location_of(*symbol).span == name.span};
    if (symbol && !declares) { return lookup(*symbol->owner, location_of(*symbol).span); }
    if (auto own{lookup(entry, name.span)}) { return own; }
    if (type) {
        if (const auto mod_type{type->get_data().as_opt<sema::types::module_t>()}) {
            if (const auto md{mod_type->imported.ast.module_doc()}; !md.empty()) {
                return std::string{md};
            }
        }
    }
    return stdx::none;
}

// An attribute's signature and summary when `target` is on its name inside an `@[...]` list
auto attribute_hover(const mod::module_t& entry, source_location target) -> stdx::option<json> {
    const auto context{lsp::attribute_context_at(std::string_view{entry.source}, target)};
    if (!context || context->in_args_of || context->after_dot) { return stdx::none; }
    const auto spec{ast::attribute_spec_of(context->word)};
    if (!spec) { return stdx::none; }

    return markdown_hover(
        fmt::format("```ghoti\n@[{}]\n```\n\n---\n\n{}", spec->signature, spec->doc));
}

// A builtin's signature and documentation when `target` is on its `@name`
auto builtin_hover(const mod::module_t& entry, source_location target) -> stdx::option<json> {
    // Only a word written after an `@` is lexed for, since that reads the file up to it
    const std::string_view source{entry.source};
    auto                   start{offset_of(source, target)};
    while (start > 0 && is_word_char(source[start - 1])) { --start; }
    const bool on_sigil{start < source.size() && source[start] == '@'};
    if (!on_sigil && (start == 0 || source[start - 1] != '@')) { return stdx::none; }

    syntax::lexer lexer{source};
    for (auto token{lexer.advance()};
         token.type != syntax::token_type_t::END && token.line <= target.line;
         token = lexer.advance()) {
        const bool covers{token.line == target.line && token.column <= target.column &&
                          target.column < token.column + token.slice.size()};
        if (!covers) { continue; }
        const auto doc{syntax::builtin_doc_of(token.slice)};
        if (!doc) { return stdx::none; }
        return markdown_hover(
            fmt::format("```ghoti\n{}\n```\n\n---\n\n{}", doc->signature, doc->doc));
    }

    return stdx::none;
}

// The declared parameters of the callable a name refers to (or declares)
auto callable_params_for(const stdx::option<sema::declaration_ref>& declaration)
    -> stdx::option<std::vector<sema::callable_param>> {
    if (!declaration) { return stdx::none; }
    return sema::callable_params(*declaration);
}

// `fn(a: i32, b: i32 = a * 2): i32`, naming each parameter (and its default) when the declaration
// wrote the names down
auto render_hover_type(const sema::type&                                      type,
                       const stdx::option<std::vector<sema::callable_param>>& names,
                       const sema::type_name_map& type_names) -> std::string {
    gsl::not_null<const sema::type*> target{&type};
    std::string_view                 prefix;
    if (const auto p{type.get_data().as_opt<sema::types::pointer>()}) {
        prefix = "^";
        target = &p->underlying;
    }
    if (const auto cl{target->get_data().as_opt<sema::types::closure_t>()}) {
        target = &cl->signature;
    }
    const auto fn{target->get_data().as_opt<sema::types::function>()};
    if (!fn || !names || names->size() != fn->params.size()) { return type.to_string(type_names); }

    std::vector<std::string> params;
    for (usize i{0}; i < fn->params.size(); ++i) {
        const auto& param{(*names)[i]};
        params.emplace_back(fmt::format("{}: {}{}{}",
                                        param.name,
                                        fn->params[i]->to_string(type_names),
                                        param.default_value.empty() ? "" : " = ",
                                        param.default_value));
    }
    if (fn->is_variadic) { params.emplace_back("..."); }
    return fmt::format(
        "{}fn({}): {}", prefix, fmt::join(params, ", "), fn->return_type.to_string(type_names));
}

// A closure's captures as a capture clause would list them, `|n, mut k, &log, &mut calls|`
auto capture_clause_of(const sema::type& type) -> stdx::option<std::string> {
    const auto closure{type.get_data().as_opt<sema::types::closure_t>()};
    if (!closure || closure->captures.empty()) { return stdx::none; }
    std::vector<std::string> entries;
    for (const auto& capture : closure->captures) {
        // A pack's elements are one capture
        const auto name{stdx::string::substr(capture.name, 0, capture.name.find('#'))};
        const auto prefix{[&] {
            switch (capture.mode) {
            case sema::types::capture_mode::OWNED:   return "mut ";
            case sema::types::capture_mode::REF:     return "&";
            case sema::types::capture_mode::MUT_REF: return "&mut ";
            default:                                 return "";
            }
        }()};
        auto       entry{fmt::format("{}{}", prefix, name)};
        if (!std::ranges::contains(entries, entry)) { entries.emplace_back(std::move(entry)); }
    }
    return fmt::format("|{}|", fmt::join(entries, ", "));
}

// The declaration statement `id` resolves to, with the module that owns it
struct resolved_decl {
    gsl::not_null<const mod::module_t*>  owner;
    gsl::not_null<const ast::decl_stmt*> decl;
};

auto statement_of(const stdx::option<sema::declaration_ref>& declaration)
    -> stdx::option<resolved_decl> {
    if (!declaration || !declaration->owner || !declaration->decl) { return stdx::none; }
    const auto decl{declaration->owner->ast.get_as_opt<ast::decl_stmt>(*declaration->decl)};
    if (!decl) { return stdx::none; }
    return resolved_decl{.owner = declaration->owner.get(), .decl = decl.get()};
}

// `where T: A + B, (cond)` as a generic function's declaration wrote it
auto where_clause_of(const resolved_decl& found) -> stdx::option<std::string> {
    const auto& owner{*found.owner};
    if (!found.decl->value) { return stdx::none; }
    const auto fn{owner.ast.get_as_opt<ast::function_expr>(*found.decl->value)};
    if (!fn || fn->where_clause.empty() || !fn->body) { return stdx::none; }

    // The clause sits between the return type and the body, before any capture clause
    auto text{owner.source_between(owner.ast.end_location_of(fn->explicit_return_type),
                                   owner.ast.location_of(*fn->body))};
    text = stdx::string::substr(text, 0, text.find('|'));
    const auto first{text.find_first_not_of(" \t\r\n")};
    const auto last{text.find_last_not_of(" \t\r\n")};
    if (first == std::string_view::npos) { return stdx::none; }
    return collapse_whitespace(stdx::string::substr(text, first, last - first + 1));
}

// A generic function's header as written, which has no type to render
auto written_header_of(const resolved_decl& found) -> stdx::option<std::string> {
    const auto& owner{*found.owner};
    if (!found.decl->value) { return stdx::none; }
    const auto fn{owner.ast.get_as_opt<ast::function_expr>(*found.decl->value)};
    if (!fn) { return stdx::none; }
    return collapse_whitespace(
        owner.source_between(owner.ast.location_of(*found.decl->value),
                             owner.ast.end_location_of(fn->explicit_return_type)));
}

// `@[derive(A, B)]` as a type's declaration wrote it
auto derive_list_of(const resolved_decl& found) -> stdx::option<std::string> {
    if (!found.decl->attributes) { return stdx::none; }
    const auto derive{found.decl->attributes->find(ast::attribute_kind::DERIVE)};
    if (!derive || derive->args.empty()) { return stdx::none; }

    // A member access starts at its `.`, so the list runs from the attribute's name instead
    const auto& owner{*found.owner};
    return fmt::format(
        "@[{})]",
        collapse_whitespace(owner.source_between(owner.ast.location_of(derive->name),
                                                 owner.ast.end_location_of(derive->args.back()))));
}

// The std path a `builtin` declaration goes by where `entry` imports std
auto std_path_for(const mod::module_manager&                   manager,
                  const mod::module_t&                         entry,
                  std::string_view                             spelled,
                  const stdx::option<sema::index::symbol_ref>& symbol)
    -> stdx::option<std::string_view> {
    const bool in_builtin{symbol && manager.has_builtin_module() &&
                          symbol->owner.get() == &manager.builtin_module()};
    // A name that declares itself isn't a use of what `builtin` declares
    if (!in_builtin || &entry == symbol->owner.get()) { return stdx::none; }
    if (!sema::imports_library(entry, "std")) { return stdx::none; }
    return sema::std_path_of(spelled);
}

// A generic's parameter or field as declared (`x: T`, `&impl I`), for a name written inside it
auto dependent_annotation(const mod::module_t&                         module,
                          const sema::index::occurrence&               hovered,
                          const stdx::option<sema::index::symbol_ref>& symbol)
    -> stdx::option<std::string> {
    if (!symbol || symbol->owner.get() != &module) { return stdx::none; }
    const auto& table{module.index.symbols()};
    const auto  declared{table.find(symbol->name)};
    using sema::index::symbol_kind;
    if (!declared || !declared->annotation ||
        (declared->kind != symbol_kind::PARAMETER && declared->kind != symbol_kind::FIELD)) {
        return stdx::none;
    }

    // Whether the hovered name is written in the function that declares the parameter `of`
    const auto inside{[&](const sema::index::symbol& of) {
        const auto generic{table.container(of)};
        if (!generic || !generic->decl) { return false; }
        const auto& tree{module.ast};
        return tree.location_of(*generic->decl) <= hovered.span.start &&
               hovered.span.start < tree.end_location_of(*generic->decl);
    }};

    const auto        type{*declared->annotation};
    const source_span span{module.ast.location_of(type), module.ast.end_location_of(type)};
    const auto        text{module.source_of(type)};
    auto              dependent{(text == "auto" || text.contains("impl ")) && inside(*declared)};
    const auto        names{module.index.occurrences()};
    for (auto name{std::ranges::lower_bound(
             names, span.start, {}, [](const auto& held) { return held.span.start; })};
         name != names.end() && name->span.start < span.end;
         ++name) {
        if (!name->symbol || name->symbol->owner.get() != &module) { continue; }
        const auto named{table.find(name->symbol->name)};
        dependent = dependent || (named && named->kind == symbol_kind::PARAMETER && inside(*named));
    }
    if (!dependent) { return stdx::none; }
    return collapse_whitespace(text);
}

// A generic function has no type until a call instantiates it, so it shows its written header
auto generic_hover(const mod::module_t&                         module,
                   const sema::index::occurrence&               name,
                   const stdx::option<sema::index::symbol_ref>& symbol,
                   const stdx::option<sema::declaration_ref>&   declaration) -> stdx::option<json> {
    const auto found{statement_of(declaration)};
    if (!found) { return stdx::none; }
    const auto header{written_header_of(*found)};
    if (!header) { return stdx::none; }

    auto signature{fmt::format("{}: {}", spelling_of(module, name), *header)};
    if (const auto clause{where_clause_of(*found)}) {
        signature = fmt::format("{} {}", signature, *clause);
    }

    const auto doc{doc_comment_for(module, name, symbol, stdx::none)};
    return markdown_hover(doc ? fmt::format("```ghoti\n{}\n```\n\n---\n\n{}", signature, *doc)
                              : fmt::format("```ghoti\n{}\n```", signature));
}

// A literal's type, which what it's given to decides: `1` is an `i64` where one is wanted
auto literal_hover(const sema::type_name_map& type_names,
                   const mod::module_t&       module,
                   source_location            target) -> stdx::option<json> {
    const auto node{expression_at(module, target)};
    if (!node || !node->any<ast::int_literal_expr,
                            ast::float_literal_expr,
                            ast::string_expr,
                            ast::bool_expr,
                            ast::nullptr_expr>()) {
        return stdx::none;
    }
    const auto rendered{module.get_sema_type(*node).to_string(type_names)};
    return json{{"contents", {{"kind", "plaintext"}, {"value", rendered}}}};
}

} // namespace

auto hover_at(const mod::module_manager& manager,
              const sema::type_name_map& type_names,
              const mod::module_t&       module,
              source_location            target) -> stdx::option<json> {
    PROFILE_FUNCTION();
    if (auto attribute{attribute_hover(module, target)}) { return attribute; }
    if (auto builtin{builtin_hover(module, target)}) { return builtin; }
    const auto name{name_at(module, target)};
    if (!name) { return literal_hover(type_names, module, target); }

    // A symbol a revision moved is read where it's written now
    const auto symbol{name->symbol.and_then(
        [&](const sema::index::symbol_ref& held) { return current_symbol(manager, held); })};
    const auto declaration{symbol.and_then(sema::declaration_of)};
    const auto type{type_of(module, *name)};
    if (!type) { return generic_hover(module, *name, symbol, declaration); }

    const auto record{symbol.and_then(record_of)};
    auto       doc{doc_comment_for(module, *name, symbol, type)};
    if (record && record->deprecation) {
        const auto note{record->deprecation->empty()
                            ? std::string{"**Deprecated**"}
                            : fmt::format("**Deprecated**: {}", *record->deprecation)};
        doc = doc ? fmt::format("{}\n\n{}", note, *doc) : note;
    }
    auto rendered{render_hover_type(*type, callable_params_for(declaration), type_names)};
    // One instance typed the name, and its declaration says what every instance has
    if (auto written{dependent_annotation(module, *name, symbol)}) {
        rendered = std::move(*written);
    }

    // A constant shows what it evaluated to
    if (record && record->value) { rendered = fmt::format("{} = {}", rendered, *record->value); }

    // A `builtin` declaration shows the std path users write, and where it really lives
    std::string signature{rendered};
    const auto  spelled{spelling_of(module, *name)};
    if (const auto std_path{std_path_for(manager, module, spelled, symbol)}) {
        signature = fmt::format("{}: {}", *std_path, signature);
        const auto origin{fmt::format("Defined in `builtin` as `builtin.{}`", spelled)};
        doc = doc ? fmt::format("{}\n\n{}", origin, *doc) : origin;
    } else if (!spelled.empty()) {
        signature = fmt::format("{}: {}", spelled, signature);
    }
    if (const auto clause{capture_clause_of(*type)}) {
        signature = fmt::format("{} {}", signature, *clause);
        if (!doc) { rendered = fmt::format("{} {}", rendered, *clause); }
    }

    // What the declaration adds that its type doesn't show
    if (const auto found{statement_of(declaration)}) {
        if (const auto clause{where_clause_of(*found)}) {
            signature = fmt::format("{} {}", signature, *clause);
            rendered  = fmt::format("{} {}", rendered, *clause);
        }
        if (const auto derives{derive_list_of(*found)}) {
            signature = fmt::format("{}\n{}", *derives, signature);
            rendered  = fmt::format("{}\n{}", *derives, rendered);
        }
    }

    if (!doc) { return json{{"contents", {{"kind", "plaintext"}, {"value", rendered}}}}; }
    return markdown_hover(fmt::format("```ghoti\n{}\n```\n\n---\n\n{}", signature, *doc));
}

} // namespace ghoti::lsp
