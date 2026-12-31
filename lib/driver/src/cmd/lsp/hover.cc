#include "driver/cmd/lsp/hover.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "ast/attribute_docs.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/regions.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/symbol_record.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "module/sema/side_tables.hh"
#include "sema/declaration.hh"
#include "sema/std_names.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "syntax/builtins.hh"
#include "syntax/keyword_docs.hh"
#include "syntax/keywords.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

namespace {

// A type's body lists this many members, then says how many more it has
constexpr usize MAX_LISTED_MEMBERS{12};

// What one hover shows: a declaration line, its docs, then facts about where it comes from
struct hover_card {
    std::string               code;
    stdx::option<std::string> doc{};
    std::vector<std::string>  facts{};
    stdx::option<source_span> range{};
};

auto render(const hover_card& card, const hover_context& context, const mod::module_t& module)
    -> json {
    std::vector<std::string> sections;
    sections.emplace_back(context.markdown ? fmt::format("```ghoti\n{}\n```", card.code)
                                           : card.code);
    if (card.doc) { sections.emplace_back(*card.doc); }
    if (!card.facts.empty()) {
        sections.emplace_back(fmt::format("{}", fmt::join(card.facts, "\n\n")));
    }

    const auto separator{context.markdown ? "\n\n---\n\n" : "\n\n"};
    json       out{{"contents",
                    {{"kind", context.markdown ? "markdown" : "plaintext"},
                     {"value", fmt::format("{}", fmt::join(sections, separator))}}}};
    if (card.range) { out.set("range", range_of(*card.range, module.source)); }
    return out;
}

// The `///` doc for whatever `name` resolves to or `//!` doc when `name` is an import alias
auto doc_comment_for(const mod::module_t&                         entry,
                     const sema::index::occurrence&               name,
                     const stdx::option<sema::index::symbol_ref>& symbol,
                     stdx::option<types::type&> type) -> stdx::option<std::string> {
    const auto lookup{[&](const mod::module_t& mod, source_span span) -> stdx::option<std::string> {
        if (const auto doc{mod.ast.doc_for(span)}) { return std::string{*doc}; }
        return stdx::none;
    }};

    const bool declares{symbol && symbol->owner.get() == &entry &&
                        location_of(*symbol).span == name.span};
    if (symbol && !declares) { return lookup(*symbol->owner, location_of(*symbol).span); }
    if (auto own{lookup(entry, name.span)}) { return own; }
    if (type) {
        if (const auto mod_type{type->get_data().as_opt<types::module_t>()}) {
            if (const auto md{mod_type->imported.ast.module_doc()}; !md.empty()) {
                return std::string{md};
            }
        }
    }
    return stdx::none;
}

// The doc an alias like `const math = std.math;` takes from what its path names
auto alias_doc(const found_declaration& alias) -> stdx::option<std::string> {
    stdx::option<std::string>                                          module_doc;
    ankerl::unordered_dense::set<gsl::not_null<const ast::decl_stmt*>> read;
    for (stdx::option<found_declaration> at{alias}; at && read.insert(at->decl).second;) {
        const auto& owner{*at->owner};
        if (!at->decl->value) { break; }
        ast::node_id named{*at->decl->value};
        if (const auto dot{owner.ast.get_as_opt<ast::dot_expr>(named)}) {
            named = dot->member;
        } else if (!owner.ast.get_as_opt<ast::identifier_expr>(named)) {
            break;
        }
        const auto use{owner.index.of(named, owner)};
        if (!use) { break; }

        const auto type{type_of(owner, *use)};
        const auto module{type ? type->get_data().as_opt<types::module_t>() : stdx::none};
        if (module && !module->imported.ast.module_doc().empty()) {
            module_doc = std::string{module->imported.ast.module_doc()};
        }
        if (!use->symbol) { break; }
        const auto& home{*use->symbol->owner};
        if (const auto doc{home.ast.doc_for(location_of(*use->symbol).span)}) {
            return std::string{*doc};
        }
        at = statement_of(*use->symbol);
    }
    return module_doc;
}

// The token covering `target`, lexing the file up to it
auto token_at(std::string_view source, source_location target) -> stdx::option<syntax::token_t> {
    syntax::lexer lexer{source};
    for (auto token{lexer.advance()};
         token.type != syntax::token_type_t::END && token.line <= target.line;
         token = lexer.advance()) {
        const bool covers{token.line == target.line && token.column <= target.column &&
                          target.column < token.column + token.slice.size()};
        if (covers) { return token; }
    }
    return stdx::none;
}

auto span_of(const syntax::token_t& token) -> source_span {
    return {{token.line, token.column}, {token.line, token.column + token.slice.size()}};
}

// An attribute's signature and summary when `target` is on its name inside an `@[...]` list
auto attribute_card(const mod::module_t& entry, source_location target)
    -> stdx::option<hover_card> {
    const auto context{lsp::attribute_context_at(std::string_view{entry.source}, target)};
    if (!context || context->in_args_of || context->after_dot) { return stdx::none; }
    const auto spec{ast::attribute_doc_of(context->word)};
    if (!spec) { return stdx::none; }
    const auto token{token_at(std::string_view{entry.source}, target)};
    return hover_card{
        .code  = fmt::format("@[{}]", spec->signature),
        .doc   = std::string{spec->doc},
        .facts = {},
        .range = token.transform(span_of),
    };
}

// A builtin's signature and documentation when `target` is on its `@name`
auto builtin_card(const mod::module_t& entry, source_location target) -> stdx::option<hover_card> {
    // Only a word written after an `@` is lexed for, since that reads the file up to it
    const std::string_view source{entry.source};
    auto                   start{offset_of(source, target)};
    while (start > 0 && is_word_char(source[start - 1])) { --start; }
    const bool on_sigil{start < source.size() && source[start] == '@'};
    if (!on_sigil && (start == 0 || source[start - 1] != '@')) { return stdx::none; }

    const auto token{token_at(source, target)};
    const auto doc{token ? syntax::builtin_doc_of(token->slice) : stdx::none};
    if (!doc) { return stdx::none; }
    return hover_card{
        .code  = std::string{doc->signature},
        .doc   = std::string{doc->doc},
        .facts = {},
        .range = span_of(*token),
    };
}

// What a region is, and what the list declaring it says it outlives
auto region_card(const mod::module_t& entry, source_location target) -> stdx::option<hover_card> {
    const region_table table{std::string_view{entry.source}};
    if (const auto name{table.reserved_at(target)}) {
        return hover_card{.code = fmt::format("'{}", *name),
                          .doc  = fmt::format("The region of {}.", reserved_region_doc(*name))};
    }
    const auto region{table.declared_at(target)};
    if (!region) { return stdx::none; }
    const auto uses{region->uses.size()};
    return hover_card{
        .code = region->bounds.empty()
                    ? fmt::format("'{}", region->name)
                    : fmt::format("'{}: '{}", region->name, fmt::join(region->bounds, " + '")),
        .doc  = fmt::format("A region, named in {} place{}. What borrows from it lasts no longer "
                            "than the memory it stands for.",
                            uses,
                            uses == 1 ? "" : "s")};
}

// A keyword, integer type or worded operator, described by the table shared with the docs site
auto keyword_card(const mod::module_t& entry, source_location target) -> stdx::option<hover_card> {
    const auto token{token_at(std::string_view{entry.source}, target)};
    if (!token) { return stdx::none; }
    using syntax::token_type_t;
    const auto slice{token->slice};
    const auto doc{[&] -> stdx::option<const syntax::keyword_doc&> {
        if (syntax::get_keyword_opt(slice) == token->type) { return syntax::keyword_doc_of(slice); }
        // `i32` and `u8` are names of a family the table writes `iN` and `uN`
        if (token->type == token_type_t::INT_TYPE && !slice.empty()) {
            return syntax::keyword_doc_of(slice.front() == 'i' ? "iN" : "uN");
        }
        // `move` is the operator only where it starts a `move x`, and a name elsewhere
        if (token->type == token_type_t::IDENT && slice == "move") {
            const auto& tree{entry.ast};
            const auto  starts_here{
                [&](ast::node_id id) { return tree.location_of(id) == span_of(*token).start; }};
            if (std::ranges::any_of(tree.nodes_of<ast::move_expr>(), starts_here)) {
                return syntax::keyword_doc_of(slice);
            }
            return stdx::none;
        }
        // `with` is the operator only between a value and its `.{ ... }`, and a name elsewhere
        if (token->type == token_type_t::IDENT && slice == "with") {
            const auto& tree{entry.ast};
            for (const auto id : tree.nodes_of<ast::with_expr>()) {
                const auto& with{tree.get_as<ast::with_expr>(id)};
                const auto  after_base{tree.end_location_of(with.base)};
                const auto  overrides{tree.location_of(ast::node_id{with.overrides})};
                if (!(target < after_base) && target < overrides) {
                    return syntax::keyword_doc_of(slice);
                }
            }
            return stdx::none;
        }
        const bool worded{
            token->type == token_type_t::QUESTION || token->type == token_type_t::BANG ||
            token->type == token_type_t::PIPE_PIPE || token->type == token_type_t::BOOLEAN_OR};
        return worded ? syntax::keyword_doc_of(slice) : stdx::none;
    }()};
    if (!doc) { return stdx::none; }
    return hover_card{
        .code  = std::string{slice},
        .doc   = std::string{doc->doc},
        .facts = {},
        .range = span_of(*token),
    };
}

// A comparison of two structs or unions, which calls a method of `builtin`'s comparison interfaces
auto operator_card(const mod::module_manager&  manager,
                   const types::type_name_map& type_names,
                   const mod::module_t&        module,
                   source_location             target) -> stdx::option<hover_card> {
    const auto token{token_at(std::string_view{module.source}, target)};
    if (!token || !manager.has_builtin_module()) { return stdx::none; }
    using syntax::token_type_t;
    const bool equality{token->type == token_type_t::EQ || token->type == token_type_t::NEQ};
    const bool ordering{token->type == token_type_t::LT || token->type == token_type_t::LT_EQ ||
                        token->type == token_type_t::GT || token->type == token_type_t::GT_EQ};
    if (!equality && !ordering) { return stdx::none; }

    // Primitive operands compare natively, an aggregate through its impl or the default
    const auto node{expression_at(module, target)};
    const auto binary{node ? module.ast.get_as_opt<ast::binary_expr>(*node) : stdx::none};
    const auto operand{binary ? module.get_sema_type_opt(binary->lhs) : stdx::none};
    const auto kind{operand ? operand->get_kind() : types::type_kind::VOID_};
    if (kind != types::type_kind::STRUCT && kind != types::type_kind::UNION) { return stdx::none; }

    const auto  interface_name{equality ? std::string_view{"PartialEquatable"}
                                        : std::string_view{"PartialComparable"}};
    const auto  method_name{equality ? std::string_view{"eq"} : std::string_view{"partial_cmp"}};
    const auto& builtin{manager.builtin_module()};
    const auto& tree{builtin.ast};
    for (const auto root : tree.get_roots()) {
        const auto decl{tree.get_as_opt<ast::decl_stmt>(root)};
        const auto iface{decl && decl->value ? tree.get_as_opt<ast::interface_expr>(*decl->value)
                                             : stdx::none};
        if (!iface || tree.get_as<ast::identifier_expr>(decl->name).name != interface_name) {
            continue;
        }
        for (const auto& method : iface->methods) {
            const auto fn{tree.get_as_opt<ast::function_expr>(method.signature)};
            if (!fn || tree.get_as<ast::identifier_expr>(method.name).name != method_name) {
                continue;
            }
            const source_span name_span{tree.location_of(method.name),
                                        tree.end_location_of(method.name)};
            const auto        doc{tree.doc_for(name_span)};
            return hover_card{
                .code  = fmt::format("pub const {} = {}",
                                     method_name,
                                     collapse_whitespace(builtin.source_between(
                                         tree.location_of(method.signature),
                                         tree.end_location_of(fn->explicit_return_type)))),
                .doc   = doc.transform([](std::string_view text) { return std::string{text}; }),
                .facts = {fmt::format("`{}` on `{}` calls `builtin.{}.{}`, from an `impl` or the "
                                      "interface's default",
                                      token->slice,
                                      operand->to_string(type_names),
                                      interface_name,
                                      method_name)},
                .range = span_of(*token),
            };
        }
    }
    return stdx::none;
}

auto render_hover_type(const types::type&                                     type,
                       const stdx::option<std::vector<sema::callable_param>>& names,
                       const types::type_name_map& type_names) -> std::string {
    gsl::not_null<const types::type*> target{&type};
    std::string_view                  prefix;
    if (const auto p{type.get_data().as_opt<types::pointer>()}) {
        prefix = "^";
        target = &p->underlying;
    }
    if (const auto cl{target->get_data().as_opt<types::closure_t>()}) { target = &cl->signature; }
    const auto fn{target->get_data().as_opt<types::function>()};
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
auto capture_clause_of(const types::type& type) -> stdx::option<std::string> {
    const auto closure{type.get_data().as_opt<types::closure_t>()};
    if (!closure || closure->captures.empty()) { return stdx::none; }
    std::vector<std::string> entries;
    for (const auto& capture : closure->captures) {
        // A pack's elements are one capture
        const auto name{stdx::string::substr(capture.name, 0, capture.name.find('#'))};
        const auto prefix{[&] {
            switch (capture.mode) {
            case types::capture_mode::OWNED:   return "mut ";
            case types::capture_mode::REF:     return "&";
            case types::capture_mode::MUT_REF: return "&mut ";
            default:                           return "";
            }
        }()};
        auto       entry{fmt::format("{}{}", prefix, name)};
        if (!std::ranges::contains(entries, entry)) { entries.emplace_back(std::move(entry)); }
    }
    return fmt::format("|{}|", fmt::join(entries, ", "));
}

// The declaration statement a name resolves to, with the module that owns it
auto statement_of(const stdx::option<sema::declaration_ref>& declaration)
    -> stdx::option<found_declaration> {
    if (!declaration || !declaration->owner || !declaration->decl) { return stdx::none; }
    const auto decl{declaration->owner->ast.get_as_opt<ast::decl_stmt>(*declaration->decl)};
    if (!decl) { return stdx::none; }
    return found_declaration{.owner = declaration->owner.get(), .decl = decl.get()};
}

// `pub const`, `let mut` and the rest, as the declaration wrote them
auto keyword_of(const ast::decl_stmt& decl) -> std::string {
    using enum ast::decl_modifiers;
    std::string out;
    out += ast::access_prefix(decl.access());
    if (decl.has_modifier(EXTERN)) { out += "extern "; }
    if (decl.has_modifier(EXPORT)) { out += "export "; }
    if (decl.has_modifier(THREADLOCAL)) { out += "threadlocal "; }
    const bool comptime{decl.has_modifier(COMPTIME)};
    const bool mut{decl.has_modifier(MUT)};
    out += comptime && mut ? "comptime let mut" : comptime ? "const" : mut ? "let mut" : "let";
    return out;
}

// `where T: A + B, (cond)` as a generic function's declaration wrote it
auto where_clause_of(const found_declaration& found) -> stdx::option<std::string> {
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

// A function's header as written, which a generic has no type to render
auto written_header_of(const found_declaration& found) -> stdx::option<std::string> {
    const auto& owner{*found.owner};
    if (!found.decl->value) { return stdx::none; }
    const auto fn{owner.ast.get_as_opt<ast::function_expr>(*found.decl->value)};
    if (!fn) { return stdx::none; }
    auto header{collapse_whitespace(
        owner.source_between(owner.ast.location_of(*found.decl->value),
                             owner.ast.end_location_of(fn->explicit_return_type)))};

    // The function's node starts at `fn`, after the word making it a generator
    switch (fn->kind) {
    case ast::function_kind::ASYNC:     return fmt::format("async {}", header);
    case ast::function_kind::GEN:       return fmt::format("gen {}", header);
    case ast::function_kind::ASYNC_GEN: return fmt::format("async gen {}", header);
    case ast::function_kind::PLAIN:     return header;
    }
    return header;
}

// `@[derive(A, B)]` as a type's declaration wrote it
auto derive_list_of(const found_declaration& found) -> stdx::option<std::string> {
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

// `struct {` with each field, variant or requirement on its own line, as the declaration wrote it
auto type_body_of(const found_declaration& found) -> stdx::option<std::string> {
    const auto& owner{*found.owner};
    const auto& tree{owner.ast};
    if (!found.decl->value) { return stdx::none; }
    const auto value{*found.decl->value};

    std::vector<std::string> lines;
    const auto written{[&](auto id) { return collapse_whitespace(owner.source_of(id)); }};
    const auto name_of{[&](ast::identifier_handle name) {
        return std::string{tree.get_as<ast::identifier_expr>(name).name};
    }};
    const auto st{tree.get_as_opt<ast::struct_expr>(value)};
    if (st && st->is_tuple()) {
        // A tuple is its element types, read on one line as it is written
        return collapse_whitespace(owner.source_of(value));
    }
    if (st) {
        for (const auto& field : st->fields) {
            lines.emplace_back(fmt::format("{}{}{}: {},",
                                           ast::access_prefix(field.access()),
                                           field.is_mutable ? "mut " : "",
                                           name_of(field.name),
                                           written(field.explicit_type)));
        }
    } else if (const auto un{tree.get_as_opt<ast::union_expr>(value)}) {
        for (const auto& field : un->fields) {
            lines.emplace_back(
                fmt::format("{}: {},", name_of(field.name), written(field.explicit_type)));
        }
    } else if (const auto en{tree.get_as_opt<ast::enum_expr>(value)}) {
        for (const auto& variant : en->enumerations) {
            lines.emplace_back(variant.value ? fmt::format("{} = {},",
                                                           name_of(variant.name),
                                                           written(ast::node_id{*variant.value}))
                                             : fmt::format("{},", name_of(variant.name)));
        }
    } else if (const auto iface{tree.get_as_opt<ast::interface_expr>(value)}) {
        for (const auto& assoc : iface->assoc_types) {
            lines.emplace_back(
                fmt::format("{}: {};", name_of(assoc.name), written(assoc.annotation)));
        }
        for (const auto& assoc : iface->assoc_consts) {
            lines.emplace_back(
                fmt::format("const {}: {};", name_of(assoc.name), written(assoc.explicit_type)));
        }
        for (const auto& method : iface->methods) {
            const auto fn{tree.get_as_opt<ast::function_expr>(method.signature)};
            if (!fn) { continue; }
            const auto header{collapse_whitespace(
                owner.source_between(tree.location_of(method.signature),
                                     tree.end_location_of(fn->explicit_return_type)))};
            lines.emplace_back(fmt::format("{}const {} = {};",
                                           ast::access_prefix(method.access()),
                                           name_of(method.name),
                                           header));
        }
    } else {
        return stdx::none;
    }

    // `packed struct`, `union(enum)` or `interface : A + B`, as written before the brace
    const auto source{owner.source_of(value)};
    auto       head{collapse_whitespace(stdx::string::substr(source, 0, source.find('{')))};
    head.erase(head.find_last_not_of(' ') + 1);
    if (lines.empty()) { return fmt::format("{} {{}}", head); }

    std::string out{fmt::format("{} {{\n", head)};
    for (usize i{0}; i < lines.size() && i < MAX_LISTED_MEMBERS; ++i) {
        out += fmt::format("    {}\n", lines[i]);
    }
    if (lines.size() > MAX_LISTED_MEMBERS) {
        out += fmt::format("    // {} more\n", lines.size() - MAX_LISTED_MEMBERS);
    }
    return out + "}";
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

auto generic_impl_around(const mod::module_t&                         module,
                         const sema::index::occurrence&               hovered,
                         const stdx::option<sema::index::symbol_ref>& symbol)
    -> stdx::option<const ast::impl_stmt&>;

// A generic's parameter or field as declared (`x: T`, `&impl I`), for a name written inside it
auto dependent_annotation(const mod::module_t&                         module,
                          const sema::index::occurrence&               hovered,
                          const stdx::option<sema::index::symbol_ref>& symbol)
    -> stdx::option<std::string> {
    if (!symbol || symbol->owner.get() != &module) { return stdx::none; }
    const auto& table{module.index.symbols()};
    const auto  declared{table.find(symbol->name)};
    using sema::index::symbol_kind;
    const bool annotated{
        declared && declared->annotation &&
        (declared->kind == symbol_kind::PARAMETER || declared->kind == symbol_kind::FIELD ||
         declared->kind == symbol_kind::VARIABLE || declared->kind == symbol_kind::CONSTANT)};
    if (!annotated) { return stdx::none; }

    // Inside a generic impl every annotation is read as written
    if (generic_impl_around(module, hovered, symbol)) {
        return collapse_whitespace(module.source_of(*declared->annotation));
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

// The `impl(T: type) ... for T` block holding both `symbol`'s declaration and `hovered`
auto generic_impl_around(const mod::module_t&                         module,
                         const sema::index::occurrence&               hovered,
                         const stdx::option<sema::index::symbol_ref>& symbol)
    -> stdx::option<const ast::impl_stmt&> {
    if (!symbol || symbol->owner.get() != &module) { return stdx::none; }
    const auto& tree{module.ast};
    const auto  declared_at{tree.location_of(symbol->name)};
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) {
        const auto&       block{tree.get_as<ast::impl_stmt>(id)};
        const source_span span{tree.location_of(id), tree.end_location_of(id)};
        const auto holds{[&](source_location at) { return span.start <= at && at < span.end; }};
        if (!block.impl_params.empty() && holds(declared_at) && holds(hovered.span.start)) {
            return block;
        }
    }
    return stdx::none;
}

// Whether `hovered` is written inside a generic function or type constructor holding `symbol`
auto inside_generic(const mod::module_t&                         module,
                    const sema::index::occurrence&               hovered,
                    const stdx::option<sema::index::symbol_ref>& symbol) -> bool {
    if (!symbol || symbol->owner.get() != &module) { return false; }
    if (generic_impl_around(module, hovered, symbol)) { return true; }
    const auto& table{module.index.symbols()};
    const auto& tree{module.ast};
    const auto  declared{table.find(symbol->name)};
    for (auto holder{declared ? table.container(*declared) : stdx::none}; holder;
         holder = table.container(*holder)) {
        const auto decl{holder->decl ? tree.get_as_opt<ast::decl_stmt>(*holder->decl) : stdx::none};
        const auto fn{decl && decl->value ? tree.get_as_opt<ast::function_expr>(*decl->value)
                                          : stdx::none};
        const bool generic{fn && std::ranges::any_of(fn->parameters, [](const auto& param) {
                               return param.is_comptime_written;
                           })};
        if (generic && tree.location_of(*holder->decl) <= hovered.span.start &&
            hovered.span.start < tree.end_location_of(*holder->decl)) {
            return true;
        }
    }
    return false;
}

// An interface's requirement as its body writes it: `pub const area = fn(&self): i32`
auto interface_member_line(const mod::module_t& owner, const sema::index::symbol& member)
    -> stdx::option<std::string> {
    const auto& tree{owner.ast};
    const auto  iface{interface_holding(owner, member.name)};
    if (!iface) { return stdx::none; }

    const auto is_member{[&](ast::identifier_handle name) {
        return ast::node_id{name}.get_index() == member.name.get_index();
    }};
    const auto written{[&](auto id) { return collapse_whitespace(owner.source_of(id)); }};
    const auto name_of{[&](ast::identifier_handle name) {
        return std::string{tree.get_as<ast::identifier_expr>(name).name};
    }};
    for (const auto& method : iface->methods) {
        const auto fn{tree.get_as_opt<ast::function_expr>(method.signature)};
        if (!is_member(method.name) || !fn) { continue; }
        const auto header{collapse_whitespace(owner.source_between(
            tree.location_of(method.signature), tree.end_location_of(fn->explicit_return_type)))};
        return fmt::format(
            "{}const {} = {}", ast::access_prefix(method.access()), name_of(method.name), header);
    }
    for (const auto& assoc : iface->assoc_types) {
        if (is_member(assoc.name)) {
            return fmt::format("{}: {}", name_of(assoc.name), written(assoc.annotation));
        }
    }
    for (const auto& assoc : iface->assoc_consts) {
        if (is_member(assoc.name)) {
            return fmt::format("const {}: {}", name_of(assoc.name), written(assoc.explicit_type));
        }
    }
    return stdx::none;
}

// What binds the capture named at `name`: `Element of `items``, `Payload of `next()``
auto binder_of(const mod::module_t& owner, ast::node_id name) -> stdx::option<std::string> {
    const auto& tree{owner.ast};
    const auto  names{[&](const stdx::option<ast::capture_t>& capture) {
        return capture && ast::node_id{capture->payload}.get_index() == name.get_index();
    }};
    const auto  written{[&](auto id) { return collapse_whitespace(owner.source_of(id)); }};

    for (const auto id : tree.nodes_of<ast::for_loop_expr>()) {
        const auto& loop{tree.get_as<ast::for_loop_expr>(id)};
        for (usize i{0}; i < loop.captures.size(); ++i) {
            if (!names(loop.captures[i]) || i >= loop.iterables.size()) { continue; }
            const auto iterable{loop.iterables[i]};
            const auto what{tree.get_as_opt<ast::range_expr>(iterable) ? "Index in" : "Element of"};
            return fmt::format("{} `{}`, in a `for` loop", what, written(iterable));
        }
    }
    // `if (x) |v|` and `while (x) |v|`, and what their `else |e|` takes
    const auto conditional{[&](ast::expr_handle                    condition,
                               const stdx::option<ast::capture_t>& payload,
                               const stdx::option<ast::capture_t>& residual,
                               std::string_view keyword) -> stdx::option<std::string> {
        if (names(payload)) {
            return fmt::format("Payload of `{}`, in `{}`", written(condition), keyword);
        }
        if (names(residual)) {
            return fmt::format(
                "What `{}` held instead, in `{}`'s `else`", written(condition), keyword);
        }
        return stdx::none;
    }};
    for (const auto id : tree.nodes_of<ast::if_expr>()) {
        const auto& branch{tree.get_as<ast::if_expr>(id)};
        if (!branch.condition) { continue; }
        if (auto found{conditional(
                *branch.condition, branch.payload_capture, branch.else_capture, "if")}) {
            return found;
        }
    }
    for (const auto id : tree.nodes_of<ast::while_loop_expr>()) {
        const auto& loop{tree.get_as<ast::while_loop_expr>(id)};
        if (auto found{
                conditional(loop.condition, loop.payload_capture, loop.else_capture, "while")}) {
            return found;
        }
    }
    // An arm's own capture: `|v|`, `p |v|`, or a variant's payload `.a(|v|)`
    const auto arm_capture{[&](ast::node_id pattern) -> stdx::option<ast::capture_t> {
        if (const auto capture{tree.get_as_opt<ast::capture_pattern_expr>(pattern)}) {
            return capture->capture;
        }
        if (const auto bound{tree.get_as_opt<ast::bound_pattern_expr>(pattern)}) {
            return bound->capture;
        }
        const auto call{tree.get_as_opt<ast::call_expr>(pattern)};
        if (!call || call->arguments.size() != 1) { return stdx::none; }
        const auto payload{call->arguments.front().as_opt<ast::expr_handle>()};
        if (!payload) { return stdx::none; }
        if (const auto capture{
                tree.get_as_opt<ast::capture_pattern_expr>(ast::node_id{*payload})}) {
            return capture->capture;
        }
        return stdx::none;
    }};
    for (const auto id : tree.nodes_of<ast::match_expr>()) {
        const auto& matched{tree.get_as<ast::match_expr>(id)};
        for (const auto& arm : matched.arms) {
            if (std::ranges::any_of(arm.patterns, [&](ast::match_pattern_handle p) {
                    return names(arm_capture(ast::node_id{p}));
                })) {
                return fmt::format("Bound by a `match` arm on `{}`", written(matched.matcher));
            }
        }
    }
    for (const auto id : tree.nodes_of<ast::errdefer_stmt>()) {
        const auto& deferred{tree.get_as<ast::errdefer_stmt>(id)};
        if (deferred.capture &&
            ast::node_id{deferred.capture->payload}.get_index() == name.get_index()) {
            return std::string{"The error an `errdefer` runs for"};
        }
    }
    const auto pattern{[&](const ast::capture_t& capture) {
        return ast::node_id{capture.payload}.get_index() == name.get_index();
    }};
    for (const auto id : tree.nodes_of<ast::capture_pattern_expr>()) {
        if (pattern(tree.get_as<ast::capture_pattern_expr>(id).capture)) {
            return std::string{"Bound by a pattern"};
        }
    }
    for (const auto id : tree.nodes_of<ast::bound_pattern_expr>()) {
        if (pattern(tree.get_as<ast::bound_pattern_expr>(id).capture)) {
            return std::string{"Bound by a pattern"};
        }
    }
    return stdx::none;
}

// What kind of thing a symbol is and what holds it: `Field of `Point``
auto origin_of(const symbol_record& record) -> stdx::option<std::string> {
    using sema::index::symbol_kind;
    const auto in{[&](std::string_view what) -> stdx::option<std::string> {
        if (record.container.empty()) { return std::string{what}; }
        return fmt::format("{} `{}`", what, record.container);
    }};
    switch (record.kind) {
    case symbol_kind::PARAMETER:        return in("Parameter of");
    case symbol_kind::FIELD:            return in("Field of");
    case symbol_kind::VARIANT:          return in("Variant of");
    case symbol_kind::INTERFACE_MEMBER: return in("Required by");
    case symbol_kind::BINDING:          return in("Bound in");
    case symbol_kind::CAPTURE:          return in("Captured in");
    case symbol_kind::LABEL:            return in("Label in");
    default:
        if (record.container.empty()) { return stdx::none; }
        return fmt::format("In `{}`", record.container);
    }
}

// The interfaces `symbol`'s type implements through `impl` blocks
auto implemented_by(const relation_index& relations, const sema::index::symbol_ref& symbol)
    -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& block : relations.impls_for(symbol)) {
        if (!block.interface) { continue; }
        auto name{fmt::format(
            "`{}`",
            block.interface->owner->ast.get_as<ast::identifier_expr>(block.interface->name).name)};
        if (!std::ranges::contains(names, name)) { names.emplace_back(std::move(name)); }
    }
    // By name, since the blocks come in the order modules were analyzed
    std::ranges::sort(names);
    return names;
}

// A literal's type, which what it's given to decides: `1` is an `i64` where one is wanted
auto literal_card(const types::type_name_map& type_names,
                  const mod::module_t&        module,
                  source_location             target) -> stdx::option<hover_card> {
    // `.{ ... }` is whatever type it initializes, its node starting at the `{`
    const bool at_dot{module.source_between(target, {target.line, target.column + 2}) == ".{"};
    const auto node{
        expression_at(module, at_dot ? source_location{target.line, target.column + 1} : target)};
    const auto init{node ? module.ast.get_as_opt<ast::initializer_expr>(*node) : stdx::none};
    const bool untyped_init{init && !init->object_type};
    if (!node || (!untyped_init && !node->any<ast::int_literal_expr,
                                              ast::float_literal_expr,
                                              ast::string_expr,
                                              ast::bool_expr,
                                              ast::nullptr_expr>())) {
        return stdx::none;
    }
    return hover_card{
        .code  = module.get_sema_type(*node).to_string(type_names),
        .doc   = stdx::none,
        .facts = {},
        .range = source_span{module.ast.location_of(*node), module.ast.end_location_of(*node)},
    };
}

// What a name is typed as: a `@field` string names its field, typed as the field is
auto name_type(const mod::module_t&               module,
               const sema::index::occurrence&     name,
               const stdx::option<symbol_record>& record) -> stdx::option<types::type&> {
    const auto node{name.node()};
    if (node && module.ast.get_as_opt<ast::string_expr>(*node)) {
        return record ? record->type : stdx::none;
    }
    return type_of(module, name);
}

// The card for a name: a declaration line built from what declares it and what analysis found
class name_card_builder {
  public:
    name_card_builder(const hover_context&           context,
                      const mod::module_t&           module,
                      const sema::index::occurrence& name)
        : context_{context}, module_{module}, name_{name},
          symbol_{name.symbol.and_then([&](const sema::index::symbol_ref& held) {
              return current_symbol(*context.manager, held);
          })},
          declaration_{symbol_.and_then(sema::declaration_of)},
          record_{symbol_.and_then(record_of)}, found_{statement_of(declaration_)},
          type_{name_type(module, name, record_)}, spelled_{spelling_of(module, name)} {}

    auto build() -> stdx::option<hover_card> {
        const auto code{declaration_line()};
        if (!code) { return stdx::none; }
        hover_card card{.code = *code, .doc = doc(), .facts = facts(), .range = name_.span};
        return card;
    }

  private:
    [[nodiscard]] auto type_names() const -> const types::type_name_map& {
        return context_.ctx->user_type_names;
    }

    [[nodiscard]] auto declares_with_statement() const -> bool {
        using sema::index::symbol_kind;
        return found_ && record_ &&
               (record_->kind == symbol_kind::CONSTANT || record_->kind == symbol_kind::VARIABLE);
    }

    // The name a declaration line gives, which is what the declaration itself calls it
    [[nodiscard]] auto declared_name() const -> std::string_view {
        return record_ ? record_->name : spelled_;
    }

    [[nodiscard]] auto declaration_line() const -> stdx::option<std::string> {
        auto line{declares_with_statement() ? statement_line() : plain_line()};
        if (!line) { return stdx::none; }
        if (found_) {
            if (const auto derives{derive_list_of(*found_)}) {
                line = fmt::format("{}\n{}", *derives, *line);
            }
        }
        return line;
    }

    // `pub const LIMIT: i32 = 10`, `let mut acc: i32`, `const Box = struct { ... }`
    [[nodiscard]] auto statement_line() const -> stdx::option<std::string> {
        const auto keyword{keyword_of(*found_->decl)};
        const auto name{declared_name()};
        if (auto body{type_body_of(*found_)}) {
            return fmt::format("{} {} = {}", keyword, name, *body);
        }

        const auto value{found_->decl->value};
        const auto fn_value{value ? found_->owner->ast.get_as_opt<ast::function_expr>(*value)
                                  : stdx::none};
        if (fn_value) {
            // A generic has no type until a call instantiates it, and a generator's returns a frame
            const bool written{!type_ || inside_generic(module_, name_, symbol_) ||
                               fn_value->kind != ast::function_kind::PLAIN};
            auto header{written ? written_header_of(*found_).value_or("")
                                : render_hover_type(
                                      *type_, sema::callable_params(*declaration_), type_names())};
            if (const auto clause{where_clause_of(*found_)}) {
                header = fmt::format("{} {}", header, *clause);
            }
            if (const auto clause{type_ ? capture_clause_of(*type_) : stdx::none}) {
                header = fmt::format("{} {}", header, *clause);
            }
            return fmt::format("{} {} = {}", keyword, name, header);
        }

        // An alias of a generic function has no type either, and shows the function it names
        if (!type_) {
            const auto target{aliased()};
            const auto header{target ? written_header_of(*target) : stdx::none};
            if (!header) { return untyped_statement(keyword, name); }
            auto line{fmt::format("{} {} = {}", keyword, name, *header)};
            if (const auto clause{where_clause_of(*target)}) {
                line = fmt::format("{} {}", line, *clause);
            }
            return line;
        }
        const auto shown{
            dependent_annotation(module_, name_, symbol_).value_or(type_->to_string(type_names()))};
        auto line{fmt::format("{} {}: {}", keyword, name, shown)};
        if (const auto clause{capture_clause_of(*type_)}) {
            line = fmt::format("{} {}", line, *clause);
        }
        if (record_->value) { line = fmt::format("{} = {}", line, *record_->value); }
        return line;
    }

    // A `let` or `const` analysis never typed, as in a generic nothing instantiates, as written
    [[nodiscard]] auto untyped_statement(std::string_view keyword, std::string_view name) const
        -> std::string {
        if (const auto written{found_->decl->explicit_type}) {
            return fmt::format("{} {}: {}",
                               keyword,
                               name,
                               collapse_whitespace(found_->owner->source_of(*written)));
        }
        return fmt::format("{} {}", keyword, name);
    }

    // `x: T` for a parameter, field, variant or capture, and for a name that declares nothing
    [[nodiscard]] auto plain_line() const -> stdx::option<std::string> {
        using sema::index::symbol_kind;
        if (record_ && record_->kind == symbol_kind::LABEL) {
            return fmt::format(":{}", record_->name);
        }
        if (auto receiver{generic_receiver()}) { return receiver; }
        if (!type_) { return untyped_line(); }

        // A module is its own description
        if (type_->get_data().is<types::module_t>()) { return type_->to_string(type_names()); }
        auto shown{
            render_hover_type(*type_, declaration_.and_then(sema::callable_params), type_names())};
        // One instance typed the name, and its declaration says what every instance has
        if (auto written{dependent_annotation(module_, name_, symbol_)}) {
            shown = std::move(*written);
        }
        if (const auto clause{capture_clause_of(*type_)}) {
            shown = fmt::format("{} {}", shown, *clause);
        }
        auto line{fmt::format("{}: {}", declared_name(), shown)};
        if (record_ && record_->value) { line = fmt::format("{} = {}", line, *record_->value); }
        return line;
    }

    // `self` in a generic impl's method, typed as the block's target is written: `self: &T`
    [[nodiscard]] auto generic_receiver() const -> stdx::option<std::string> {
        using sema::index::symbol_kind;
        if (!record_ || record_->kind != symbol_kind::PARAMETER) { return stdx::none; }
        const auto block{generic_impl_around(module_, name_, symbol_)};
        const auto declared{module_.index.symbols().find(symbol_->name)};
        if (!block || !declared || declared->annotation) { return stdx::none; }
        const auto before{module_.source_between({0, 0}, module_.ast.location_of(symbol_->name))};
        const auto prefix{before.ends_with("&mut ") ? "&mut " : before.ends_with('&') ? "&" : ""};
        return fmt::format("{}: {}{}",
                           declared_name(),
                           prefix,
                           collapse_whitespace(module_.source_of(block->target_type)));
    }

    // A name analysis gave no type: a generic's parameter, a receiver, an interface's requirement
    [[nodiscard]] auto untyped_line() const -> stdx::option<std::string> {
        using sema::index::symbol_kind;
        if (!symbol_) {
            const bool builtin{spelled_ == "builtin" && context_.manager->has_builtin_module()};
            return builtin ? stdx::option<std::string>{"module builtin"} : stdx::none;
        }
        const auto& owner{*symbol_->owner};
        const auto  declared{owner.index.symbols().find(symbol_->name)};
        if (!declared) { return stdx::none; }
        if (declared->kind == symbol_kind::INTERFACE_MEMBER) {
            return interface_member_line(owner, *declared);
        }
        if (declared->kind != symbol_kind::PARAMETER) { return stdx::none; }

        // `T: type` is always `comptime`
        if (declared->annotation) {
            const auto written{collapse_whitespace(owner.source_of(*declared->annotation))};
            return fmt::format(
                "{}{}: {}", written == "type" ? "comptime " : "", declared_name(), written);
        }

        // A receiver is written `self`, `&self` or `&mut self`
        const auto before{owner.source_between({0, 0}, owner.ast.location_of(symbol_->name))};
        const auto prefix{before.ends_with("&mut ") ? "&mut " : before.ends_with('&') ? "&" : ""};
        return fmt::format("{}{}", prefix, declared_name());
    }

    // The function declaration an alias like `pub const println = stdio.println;` names
    [[nodiscard]] auto aliased() const -> stdx::option<found_declaration> {
        return found_ ? aliased_function(*found_) : stdx::none;
    }

    // Whether the declaration has a `///` of its own
    [[nodiscard]] auto written_doc() const -> bool {
        const auto&       tree{found_->owner->ast};
        const source_span span{tree.location_of(found_->decl->name),
                               tree.end_location_of(found_->decl->name)};
        return tree.doc_for(span).has_value();
    }

    [[nodiscard]] auto doc() const -> stdx::option<std::string> {
        auto doc{doc_comment_for(module_, name_, symbol_, type_)};
        // The `builtin` module is named without an import, so nothing typed it
        if (!doc && !symbol_ && spelled_ == "builtin" && context_.manager->has_builtin_module()) {
            if (const auto md{context_.manager->builtin_module().ast.module_doc()}; !md.empty()) {
                doc = std::string{md};
            }
        }
        // An impl's method without docs of its own reads the interface member it implements
        const bool method{found_ && found_->decl->value &&
                          found_->owner->ast.get_as_opt<ast::function_expr>(*found_->decl->value)};
        if (!doc && method) {
            if (const auto required{interface_member_of(*context_.manager, *symbol_)}) {
                if (const auto found{required->owner->ast.doc_for(location_of(*required).span)}) {
                    doc = std::string{*found};
                }
            }
        }
        // An alias without a `///` of its own reads what it names, before any module's `//!`
        const bool constant{found_ && found_->decl->has_modifier(ast::decl_modifiers::COMPTIME) &&
                            !found_->decl->has_modifier(ast::decl_modifiers::MUT)};
        if (constant && !written_doc()) {
            if (auto inherited{alias_doc(*found_)}) { doc = std::move(inherited); }
        }
        if (record_ && record_->deprecation) {
            const auto note{record_->deprecation->empty()
                                ? std::string{"**Deprecated**"}
                                : fmt::format("**Deprecated**: {}", *record_->deprecation)};
            doc = doc ? fmt::format("{}\n\n{}", note, *doc) : note;
        }
        return doc;
    }

    [[nodiscard]] auto facts() const -> std::vector<std::string> {
        std::vector<std::string> out;
        if (record_) {
            // A capture says what it was taken from, and where
            auto binder{record_->kind == sema::index::symbol_kind::BINDING && symbol_
                            ? binder_of(*symbol_->owner, symbol_->name)
                            : stdx::none};
            if (binder && !record_->container.empty()) {
                *binder += fmt::format(" in `{}`", record_->container);
            }
            if (auto origin{binder ? std::move(binder) : origin_of(*record_)}) {
                out.emplace_back(std::move(*origin));
            }
        }

        if (const auto target{type_ ? stdx::none : aliased()}) {
            out.emplace_back(fmt::format(
                "Alias of `{}` in `{}`",
                target->owner->ast.get_as<ast::identifier_expr>(target->decl->name).name,
                path_utils::module_file(target->owner->path)));
        } else if (!type_ && declares_with_statement() && record_ && !record_->container.empty()) {
            out.emplace_back(fmt::format("No type yet: nothing has called or instantiated `{}`, so "
                                         "its body hasn't been analyzed",
                                         record_->container));
        }

        // What a call left out, and what said it instead
        if (const auto node{name_.node()}) {
            for (const auto& [param, value, by_default] :
                 module_.index.settled(node->get_index())) {
                out.emplace_back(
                    fmt::format("`{}` is `{}`, {}",
                                param,
                                value,
                                by_default ? "its default" : "from what the result is used as"));
            }
        }

        // A name declared in another file says which
        if (symbol_ && symbol_->owner.get() != &module_) {
            out.emplace_back(
                fmt::format("From `{}`", path_utils::module_file(symbol_->owner->path)));
        }

        // A `builtin` declaration shows the std path users write, and where it really lives
        if (const auto std_path{std_path_for(*context_.manager, module_, spelled_, symbol_)}) {
            out.emplace_back(
                fmt::format("`{}`, defined in `builtin` as `builtin.{}`", *std_path, spelled_));
        }

        if (!symbol_) { return out; }
        if (const auto layout{symbol_->owner->index.layout_of(symbol_->name)}) {
            out.emplace_back(
                fmt::format("Size {} bytes, alignment {}", layout->size, layout->align));
        }
        if (const auto future{symbol_->owner->index.future_of(symbol_->name)}) {
            out.emplace_back(fmt::format("A call gives a {} of `{}`, {} bytes with its frame",
                                         future->is_async    ? "future"
                                         : future->is_stream ? "stream"
                                                             : "generator",
                                         future->output,
                                         future->size));
        }
        if (const auto borrows{result_borrows()}; !borrows.empty()) {
            out.emplace_back(fmt::format("The result borrows from {}", borrows));
        }
        if (const auto moved{moved_before()}) {
            out.emplace_back(fmt::format(
                "Moved at line {}, so it holds no value until it is assigned again", *moved + 1));
        }
        const bool names_type{type_ && type_->get_kind() == types::type_kind::TYPE};
        if (context_.relations && names_type) {
            const auto interfaces{implemented_by(context_.relations(), *symbol_)};
            if (!interfaces.empty()) {
                out.emplace_back(fmt::format("Implements {}", fmt::join(interfaces, ", ")));
            }
        }
        return out;
    }

    // What the function named here borrows from, by its module or by an analysis over it
    [[nodiscard]] auto result_borrows() const -> std::string {
        std::string shown{symbol_->owner->index.borrows_of(symbol_->name).value_or("")};
        const auto& over{context_.ctx->shown_borrows};
        const auto  held{over.find(symbol_->owner)};
        if (held == over.end()) { return shown; }
        const auto found{held->second.find(symbol_->name.get_index())};
        if (found != held->second.end()) { sema::index::keep_fuller(shown, found->second); }
        return shown;
    }

    // The line of the last `move` of this binding written before the name hovered, if there is one
    [[nodiscard]] auto moved_before() const -> stdx::option<usize> {
        if (!symbol_ || symbol_->owner.get() != &module_) { return stdx::none; }
        const auto&         tree{module_.ast};
        stdx::option<usize> line;
        const auto          note{[&](ast::node_id moved, source_location at) {
            const auto named{module_.index.of(moved, module_)};
            const bool is_this{named && named->span.start == name_.span.start};
            if (!named || is_this || named->symbol != symbol_ || !(at < name_.span.start)) {
                return;
            }
            if (!line || *line < at.line) { line = at.line; }
        }};
        for (const auto id : tree.nodes_of<ast::move_expr>()) {
            note(ast::node_id{tree.get_as<ast::move_expr>(id).rhs}, tree.location_of(id));
        }
        for (const auto id : tree.nodes_of<ast::function_expr>()) {
            for (const auto& entry : tree.get_as<ast::function_expr>(id).captures) {
                if (entry.how != ast::closure_capture::mode::MOVE &&
                    entry.how != ast::closure_capture::mode::MOVE_OWNED) {
                    continue;
                }
                const ast::node_id name{entry.name};
                note(name, tree.location_of(name));
            }
        }
        return line;
    }

  private:
    const hover_context&                  context_;
    const mod::module_t&                  module_;
    const sema::index::occurrence&        name_;
    stdx::option<sema::index::symbol_ref> symbol_;
    stdx::option<sema::declaration_ref>   declaration_;
    stdx::option<symbol_record>           record_;
    stdx::option<found_declaration>       found_;
    stdx::option<types::type&>            type_;
    std::string_view                      spelled_;
};

} // namespace

auto hover_at(const hover_context& context, const mod::module_t& module, source_location target)
    -> stdx::option<json> {
    PROFILE_FUNCTION();
    const auto card{[&] -> stdx::option<hover_card> {
        if (auto attribute{attribute_card(module, target)}) { return attribute; }
        if (auto builtin{builtin_card(module, target)}) { return builtin; }
        if (const auto name{name_at(module, target)}) {
            if (auto named{name_card_builder{context, module, *name}.build()}) { return named; }
        }
        if (auto literal{literal_card(context.ctx->user_type_names, module, target)}) {
            return literal;
        }
        if (auto op{
                operator_card(*context.manager, context.ctx->user_type_names, module, target)}) {
            return op;
        }
        if (auto region{region_card(module, target)}) { return region; }
        return keyword_card(module, target);
    }()};
    if (!card) { return stdx::none; }
    return render(*card, context, module);
}

} // namespace ghoti::lsp
