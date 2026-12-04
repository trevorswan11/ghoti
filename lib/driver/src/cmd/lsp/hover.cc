#include "driver/cmd/lsp/hover.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/declaration.hh"
#include "compiler/sema/std_names.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The `///` doc for whatever `id` resolves to (following go-to-definition across modules),
// falling back to an imported module's `//!` doc when `id` is an import alias.
auto doc_comment_for(const mod::module_manager& manager,
                     const mod::module_t&       entry,
                     ast::node_id               id,
                     stdx::option<sema::type&>  type) -> stdx::option<std::string> {
    const auto lookup{[&](const mod::module_t& mod, source_span span) -> stdx::option<std::string> {
        if (const auto doc{mod.ast.doc_for(span)}) { return std::string{*doc}; }
        return stdx::none;
    }};

    if (const auto def{entry.get_identifier_definition(id)}) {
        for (const auto& [path, mod] : manager) {
            if (path == def->path) { return lookup(*mod, def->span); }
        }
        // The compiler-provided `builtin` module lives outside the module table
        if (manager.has_builtin_module() && manager.builtin_module().path == def->path) {
            return lookup(manager.builtin_module(), def->span);
        }
        return lookup(entry, def->span);
    }

    if (auto own{lookup(entry, {entry.ast.location_of(id), entry.ast.end_location_of(id)})}) {
        return own;
    }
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
auto attribute_hover(const mod::module_t& entry, source_location target)
    -> stdx::option<nlohmann::json> {
    const auto context{lsp::attribute_context_at(std::string_view{entry.source}, target)};
    if (!context || context->in_args_of || context->after_dot) { return stdx::none; }
    const auto spec{ast::attribute_spec_of(context->word)};
    if (!spec) { return stdx::none; }

    nlohmann::json hover;
    hover["contents"]["kind"] = "markdown";
    hover["contents"]["value"] =
        fmt::format("```ghoti\n@[{}]\n```\n\n---\n\n{}", spec->signature, spec->doc);
    return hover;
}

// `**Deprecated**: <message>` when `id` refers to a `@[deprecated]` declaration
auto deprecation_note_for(const mod::module_t& entry, ast::node_id id)
    -> stdx::option<std::string> {
    const auto declaration{entry.get_identifier_declaration(id)};
    if (!declaration || !declaration->owner || !declaration->decl) { return stdx::none; }
    const auto& owner{*declaration->owner};
    const auto  decl{owner.ast.get_as_opt<ast::decl_stmt>(*declaration->decl)};
    if (!decl || !decl->attributes) { return stdx::none; }
    const auto deprecation{decl->attributes->find(ast::attribute_kind::DEPRECATED)};
    if (!deprecation) { return stdx::none; }
    if (deprecation->args.empty()) { return std::string{"**Deprecated**"}; }
    const auto message{owner.ast.get_as_opt<ast::string_expr>(deprecation->args.front())};
    return fmt::format("**Deprecated**: {}", message ? message->value : std::string_view{});
}

// The declared parameters of the callable `id` refers to (or declares)
auto callable_params_for(const mod::module_t& entry, ast::node_id id)
    -> stdx::option<std::vector<sema::callable_param>> {
    const auto declaration{entry.get_identifier_declaration(id)};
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
        const auto name{capture.name.substr(0, capture.name.find('#'))};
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

// `text` with each run of whitespace made one space, so written code fits one hover line
auto collapse_whitespace(std::string_view text) -> std::string {
    std::string out;
    bool        spaced{false};
    for (const char c : text) {
        const bool space{c == ' ' || c == '\t' || c == '\r' || c == '\n'};
        if (space && spaced) { continue; }
        out += space ? ' ' : c;
        spaced = space;
    }
    return out;
}

// The declaration statement `id` resolves to, with the module that owns it
struct resolved_decl {
    gsl::not_null<const mod::module_t*>  owner;
    gsl::not_null<const ast::decl_stmt*> decl;
};

auto declaration_of(const mod::module_t& entry, ast::node_id id) -> stdx::option<resolved_decl> {
    const auto declaration{entry.get_identifier_declaration(id)};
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
    text = text.substr(0, text.find('|'));
    const auto first{text.find_first_not_of(" \t\r\n")};
    const auto last{text.find_last_not_of(" \t\r\n")};
    if (first == std::string_view::npos) { return stdx::none; }
    return collapse_whitespace(text.substr(first, last - first + 1));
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
auto std_path_for(const mod::module_manager& manager, const mod::module_t& entry, ast::node_id id)
    -> stdx::option<std::string_view> {
    const auto def{entry.get_identifier_definition(id)};
    if (!def || !manager.has_builtin_module() || manager.builtin_module().path != def->path) {
        return stdx::none;
    }
    const auto ident{entry.ast.get_as_opt<ast::identifier_expr>(id)};
    if (!ident || !sema::imports_library(entry, "std")) { return stdx::none; }
    return sema::std_path_of(ident->name);
}

// A generic function has no type until a call instantiates it, so it shows its written header
auto generic_hover(const mod::module_manager& manager, const mod::module_t& module, ast::node_id id)
    -> stdx::option<nlohmann::json> {
    const auto found{declaration_of(module, id)};
    if (!found) { return stdx::none; }
    const auto header{written_header_of(*found)};
    if (!header) { return stdx::none; }

    std::string signature{*header};
    if (const auto ident{module.ast.get_as_opt<ast::identifier_expr>(id)}) {
        signature = fmt::format("{}: {}", ident->name, signature);
    }
    if (const auto clause{where_clause_of(*found)}) {
        signature = fmt::format("{} {}", signature, *clause);
    }

    nlohmann::json hover;
    hover["contents"]["kind"] = "markdown";
    const auto doc{doc_comment_for(manager, module, id, stdx::none)};
    hover["contents"]["value"] =
        doc ? fmt::format("```ghoti\n{}\n```\n\n---\n\n{}", signature, *doc)
            : fmt::format("```ghoti\n{}\n```", signature);
    return hover;
}

} // namespace

auto hover_at(const mod::module_manager& manager,
              const sema::type_name_map& type_names,
              const mod::module_t&       module,
              source_location            target) -> stdx::option<nlohmann::json> {
    if (auto attribute{attribute_hover(module, target)}) { return attribute; }
    const auto id{identifier_at(module, target)};
    if (!id) { return stdx::none; }

    const auto type{module.get_sema_type_opt(*id)};
    if (!type) { return generic_hover(manager, module, *id); }

    auto doc{doc_comment_for(manager, module, *id, type)};
    if (const auto note{deprecation_note_for(module, *id)}) {
        doc = doc ? fmt::format("{}\n\n{}", *note, *doc) : *note;
    }
    auto rendered{render_hover_type(*type, callable_params_for(module, *id), type_names)};

    // A `builtin` declaration shows the std path users write, and where it really lives
    std::string signature{rendered};
    const auto  ident{module.ast.get_as_opt<ast::identifier_expr>(*id)};
    if (const auto std_path{std_path_for(manager, module, *id)}) {
        signature = fmt::format("{}: {}", *std_path, signature);
        const auto origin{fmt::format("Defined in `builtin` as `builtin.{}`", ident->name)};
        doc = doc ? fmt::format("{}\n\n{}", origin, *doc) : origin;
    } else if (ident && !ident->name.empty()) {
        signature = fmt::format("{}: {}", ident->name, signature);
    }
    if (const auto clause{capture_clause_of(*type)}) {
        signature = fmt::format("{} {}", signature, *clause);
        if (!doc) { rendered = fmt::format("{} {}", rendered, *clause); }
    }

    // What the declaration adds that its type doesn't show
    if (const auto found{declaration_of(module, *id)}) {
        if (const auto clause{where_clause_of(*found)}) {
            signature = fmt::format("{} {}", signature, *clause);
            rendered  = fmt::format("{} {}", rendered, *clause);
        }
        if (const auto derives{derive_list_of(*found)}) {
            signature = fmt::format("{}\n{}", *derives, signature);
            rendered  = fmt::format("{}\n{}", *derives, rendered);
        }
    }

    nlohmann::json hover;
    hover["contents"]["kind"] = doc ? "markdown" : "plaintext";
    hover["contents"]["value"] =
        doc ? fmt::format("```ghoti\n{}\n```\n\n---\n\n{}", signature, *doc) : rendered;
    return hover;
}

} // namespace ghoti::lsp
