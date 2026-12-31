#include "driver/cmd/lsp/signature_help.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "module/sema/index.hh"
#include "sema/declaration.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "syntax/lexer.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

namespace {

using syntax::token_t;
using syntax::token_type_t;

// A signature as LSP shows it: the whole label, each parameter's part of it and its doc
struct signature {
    std::string                          label;
    std::vector<std::pair<usize, usize>> parameters;
    std::vector<std::string>             parameter_docs;
    std::string                          doc;
    bool                                 variadic{false};
};

[[nodiscard]] auto location_of(const token_t& token) -> source_location {
    return {token.line, token.column};
}

// The tokens before `target`, comments left out
[[nodiscard]] auto tokens_before(std::string_view source, source_location target)
    -> std::vector<token_t> {
    std::vector<token_t> tokens;
    syntax::lexer        lexer{source};
    for (auto token{lexer.advance()}; token.type != token_type_t::END; token = lexer.advance()) {
        if (location_of(token) >= target) { break; }
        const bool comment{token.type == token_type_t::COMMENT ||
                           token.type == token_type_t::DOC_COMMENT ||
                           token.type == token_type_t::MODULE_DOC_COMMENT};
        if (!comment) { tokens.emplace_back(token); }
    }
    return tokens;
}

// The bracket still open at the end of `tokens`, and the commas between it and the end
struct open_bracket {
    usize index;
    usize commas;
};

[[nodiscard]] auto innermost_open(gsl::span<const token_t> tokens) -> stdx::option<open_bracket> {
    i32   depth{0};
    usize commas{0};
    for (usize i{tokens.size()}; i-- > 0;) {
        switch (tokens[i].type) {
        case token_type_t::RPAREN:
        case token_type_t::RBRACKET:
        case token_type_t::RBRACE:   ++depth; break;
        case token_type_t::LPAREN:
        case token_type_t::LBRACKET:
        case token_type_t::LBRACE:
        case token_type_t::AT_LBRACKET:
            if (depth == 0) { return open_bracket{.index = i, .commas = commas}; }
            --depth;
            break;
        case token_type_t::COMMA:
            if (depth == 0) { ++commas; }
            break;
        case token_type_t::SEMICOLON:
            if (depth == 0) { return stdx::none; }
            break;
        default: break;
        }
    }
    return stdx::none;
}

// The `a.b.c` path written right before `tokens[end]`, as the indexes of its names and dots
[[nodiscard]] auto path_before(gsl::span<const token_t> tokens, usize end) -> std::vector<usize> {
    std::vector<usize> path;
    bool               want_name{true};
    for (usize i{end}; i-- > 0;) {
        const auto type{tokens[i].type};
        const bool name{type == token_type_t::IDENT || type == token_type_t::BUILTIN};
        if (want_name ? !name : type != token_type_t::DOT) { break; }
        path.insert(path.begin(), i);
        want_name = !want_name;
    }
    return path;
}

// The text from the first of `path`'s tokens to the end of its last
[[nodiscard]] auto text_of(gsl::span<const token_t> tokens, gsl::span<const usize> path)
    -> std::string_view {
    const auto& first{tokens[path.front()]};
    const auto& last{tokens[path.back()]};
    // NOLINTBEGIN(bugprone-suspicious-stringview-data-usage): both pointers are into one source
    return {first.slice.data(),
            static_cast<usize>(last.slice.data() + last.slice.size() - first.slice.data())};
    // NOLINTEND(bugprone-suspicious-stringview-data-usage)
}

// `name(a, b): R` from parameter texts, recording where each one sits in the label
auto build_signature(std::string_view         name,
                     std::vector<std::string> params,
                     std::string_view         returns) -> signature {
    signature out{
        .label = fmt::format("{}(", name), .parameters = {}, .parameter_docs = {}, .doc = {}};
    for (usize i{0}; i < params.size(); ++i) {
        if (i > 0) { out.label += ", "; }
        const auto start{out.label.size()};
        out.label += params[i];
        out.parameters.emplace_back(start, out.label.size());
    }
    out.label += fmt::format("): {}", returns);
    out.parameter_docs.resize(params.size());
    return out;
}

// The signature a function literal wrote, `self` left out when the call passes it as a receiver
auto written_signature(const mod::module_t&      owner,
                       std::string_view          name,
                       const ast::function_expr& fn,
                       bool                      receiver_passed) -> signature {
    const auto&              tree{owner.ast};
    std::vector<std::string> params;
    std::vector<std::string> docs;
    if (fn.self && !receiver_passed) {
        const auto self_name{tree.get_as_opt<ast::identifier_expr>(fn.self->name)};
        params.emplace_back(fmt::format(
            "{}{}", fn.self->modifier.is_ref() ? "&" : "", self_name ? self_name->name : "self"));
        docs.emplace_back();
    }
    for (const auto& param : fn.parameters) {
        auto end{tree.end_location_of(param.name)};
        if (param.default_value) {
            end = tree.end_location_of(*param.default_value);
        } else if (param.explicit_type) {
            end = tree.end_location_of(*param.explicit_type);
        }
        const source_span name_span{tree.location_of(param.name), tree.end_location_of(param.name)};
        // A pack's `...` follows its type, past where the type ends
        params.emplace_back(fmt::format(
            "{}{}{}",
            param.is_comptime_written ? "comptime " : "",
            collapse_whitespace(owner.source_between(tree.location_of(param.name), end)),
            param.is_pack ? "..." : ""));
        const auto doc{tree.doc_for(name_span)};
        docs.emplace_back(doc ? std::string{*doc} : std::string{});
    }
    if (fn.variadic) {
        params.emplace_back("...");
        docs.emplace_back();
    }

    auto out{build_signature(name, std::move(params), owner.source_of(fn.explicit_return_type))};
    out.parameter_docs = std::move(docs);
    out.variadic       = fn.variadic;
    return out;
}

// The function literal a declaration holds, and its name
auto declared_function(const found_declaration& found) -> stdx::option<const ast::function_expr&> {
    if (!found.decl->value) { return stdx::none; }
    return found.owner->ast.get_as_opt<ast::function_expr>(*found.decl->value);
}

auto declared_signature(const found_declaration& found, bool receiver_passed)
    -> stdx::option<signature> {
    const auto fn{declared_function(found)};
    const auto name{found.owner->ast.get_as_opt<ast::identifier_expr>(found.decl->name)};
    if (!fn || !name) { return stdx::none; }
    auto              out{written_signature(*found.owner, name->name, *fn, receiver_passed)};
    const auto&       tree{found.owner->ast};
    const source_span span{tree.location_of(found.decl->name),
                           tree.end_location_of(found.decl->name)};
    if (const auto doc{tree.doc_for(span)}) { out.doc = std::string{*doc}; }
    return out;
}

// Whether a declaration is a member of an `impl(T: type) ...` block
[[nodiscard]] auto in_generic_impl(const found_declaration& found) -> bool {
    const auto& tree{found.owner->ast};
    return std::ranges::any_of(tree.nodes_of<ast::impl_stmt>(), [&](ast::node_id id) {
        const auto& block{tree.get_as<ast::impl_stmt>(id)};
        return !block.impl_params.empty() &&
               std::ranges::any_of(block.members, [&](const auto member) {
                   const auto decl{tree.get_as_opt<ast::decl_stmt>(member)};
                   return decl && ast::node_id{decl->name}.get_index() ==
                                      ast::node_id{found.decl->name}.get_index();
               });
    });
}

// The signature an interface writes for the member `symbol` declares
auto interface_signature(const sema::index::symbol_ref& symbol, bool receiver_passed)
    -> stdx::option<signature> {
    const auto& owner{*symbol.owner};
    const auto  iface{interface_holding(owner, symbol.name)};
    if (!iface) { return stdx::none; }
    for (const auto& method : iface->methods) {
        if (ast::node_id{method.name}.get_index() != symbol.name.get_index()) { continue; }
        const auto fn{owner.ast.get_as_opt<ast::function_expr>(method.signature)};
        if (!fn) { return stdx::none; }
        auto              out{written_signature(
            owner, owner.ast.get_as<ast::identifier_expr>(method.name).name, *fn, receiver_passed)};
        const source_span span{owner.ast.location_of(method.name),
                               owner.ast.end_location_of(method.name)};
        if (const auto doc{owner.ast.doc_for(span)}) { out.doc = std::string{*doc}; }
        return out;
    }
    return stdx::none;
}

// The signature of the analyzed callable named at `at`, from its type
auto analyzed_signature(const mod::module_t&        module,
                        const types::type_name_map& type_names,
                        source_location             at,
                        bool                        receiver_passed) -> stdx::option<signature> {
    const auto id{identifier_at(module, at)};
    if (!id) { return stdx::none; }
    const auto type{module.get_sema_type_opt(*id)};
    const auto ident{module.ast.get_as_opt<ast::identifier_expr>(*id)};
    if (!type || !ident) { return stdx::none; }
    gsl::not_null<const types::type*> target{&*type};
    if (const auto closure{target->get_data().as_opt<types::closure_t>()}) {
        target = &closure->signature;
    }
    const auto fn{target->get_data().as_opt<types::function>()};
    if (!fn) { return stdx::none; }

    const auto declaration{sema::declaration_at(module, *id)};
    const auto names{declaration ? sema::callable_params(*declaration) : stdx::none};
    const bool named{names && names->size() == fn->params.size()};
    // A method's type lists `self` first, which a receiver passes
    const usize skip{receiver_passed && named && !names->empty() && names->front().name == "self"
                         ? usize{1}
                         : usize{0}};
    std::vector<std::string> params;
    for (usize i{skip}; i < fn->params.size(); ++i) {
        const auto type_text{fn->params[i]->to_string(type_names)};
        if (!named) {
            params.emplace_back(type_text);
            continue;
        }
        const auto& param{(*names)[i]};
        params.emplace_back(fmt::format("{}: {}{}{}",
                                        param.name,
                                        type_text,
                                        param.default_value.empty() ? "" : " = ",
                                        param.default_value));
    }
    if (fn->is_variadic) { params.emplace_back("..."); }
    auto out{
        build_signature(ident->name, std::move(params), fn->return_type.to_string(type_names))};
    out.variadic = fn->is_variadic;
    return out;
}

// A builtin's signature from the builtin table, its parameters cut at the top-level commas
auto builtin_signature(std::string_view name) -> stdx::option<signature> {
    const auto doc{syntax::builtin_doc_of(name)};
    if (!doc) { return stdx::none; }
    signature out{.label          = std::string{doc->signature},
                  .parameters     = {},
                  .parameter_docs = {},
                  .doc            = std::string{doc->doc}};

    const auto open{out.label.find('(')};
    if (open == std::string::npos) { return out; }
    usize depth{0};
    auto  start{open + 1};
    for (auto i{open}; i < out.label.size(); ++i) {
        const char c{out.label[i]};
        const bool closes{c == ')' && depth == 1};
        if (closes || (c == ',' && depth == 1)) {
            if (i > start) { out.parameters.emplace_back(start, i); }
            if (closes) { break; }
            // The next parameter starts after the comma's space
            start = i + 2;
        } else if (c == '(' || c == '[') {
            ++depth;
        } else if (c == ')' || c == ']') {
            --depth;
        }
    }
    out.parameter_docs.resize(out.parameters.size());
    out.variadic = out.label.contains("...");
    return out;
}

// Whether the receiver written before the callee is a value, which passes itself as `self`
[[nodiscard]] auto passes_receiver(const mod::module_t& module, const call_context& context)
    -> bool {
    if (context.callee.starts_with('.')) { return context.on_value; }
    if (!context.receiver_at) { return false; }
    const auto name{name_at(module, *context.receiver_at)};
    const auto type{name ? type_of(module, *name) : stdx::none};
    if (!type) { return false; }
    return type->get_kind() != types::type_kind::TYPE && !type->get_data().is<types::module_t>();
}

// Call signatures: own declaration, implemented interface item, then typed generic instance
auto call_signatures(const mod::module_manager&  manager,
                     const types::type_name_map& type_names,
                     const mod::module_t&        module,
                     const call_context&         context) -> std::vector<signature> {
    std::vector<signature> found;
    const auto             add{[&](stdx::option<signature> candidate) {
        if (!candidate) { return; }
        const bool seen{std::ranges::any_of(
            found, [&](const signature& held) { return held.label == candidate->label; })};
        if (!seen) { found.emplace_back(std::move(*candidate)); }
    }};
    if (context.callee.starts_with('@')) {
        add(builtin_signature(context.callee));
        return found;
    }

    const bool receiver{passes_receiver(module, context)};
    const auto name{name_at(module, context.callee_at)};
    const auto symbol{name && name->symbol ? current_symbol(manager, *name->symbol) : stdx::none};
    auto       declared{symbol ? statement_of(*symbol) : stdx::none};
    if (declared && !declared_function(*declared)) { declared = aliased_function(*declared); }

    // A body analysis never reached is still read through its path
    if (!declared && !context.callee.starts_with('.')) {
        std::vector<std::string_view> path;
        for (usize from{0}; from <= context.callee.size();) {
            const auto dot{std::min(context.callee.find('.', from), context.callee.size())};
            path.emplace_back(context.callee.substr(from, dot - from));
            from = dot + 1;
        }
        declared = resolve_declaration(manager, module, path);
    }

    if (declared) { add(declared_signature(*declared, receiver)); }
    if (symbol) {
        if (const auto required{interface_member_of(manager, *symbol)}) {
            add(interface_signature(*required, receiver));
        }
    }
    // A generic's instance shows what its arguments were inferred as, a generic impl's method too
    const auto fn{declared ? declared_function(*declared) : stdx::none};
    const bool generic{
        fn && (std::ranges::any_of(fn->parameters,
                                   [](const auto& param) { return param.is_comptime_written; }) ||
               in_generic_impl(*declared))};
    if (!declared || generic) {
        add(analyzed_signature(module, type_names, context.callee_at, receiver));
    }
    return found;
}

// One field of a struct as an initializer shows it: its text, name and doc
struct field_entry {
    std::string      text;
    std::string_view name;
    std::string      doc;
};

// `Point{ x: i32, y: i32 = 0 }`, marking the field being written or the first no entry names
auto fields_signature(std::string_view                type_name,
                      const std::vector<field_entry>& fields,
                      const initializer_context&      context)
    -> stdx::option<std::pair<signature, usize>> {
    if (fields.empty()) { return stdx::none; }
    signature           out{.label          = fmt::format("{}{{ ", type_name),
                            .parameters     = {},
                            .parameter_docs = {},
                            .doc            = {}};
    stdx::option<usize> active;
    stdx::option<usize> unwritten;
    for (usize i{0}; i < fields.size(); ++i) {
        if (i > 0) { out.label += ", "; }
        const auto start{out.label.size()};
        out.label += fields[i].text;
        out.parameters.emplace_back(start, out.label.size());
        out.parameter_docs.emplace_back(fields[i].doc);
        if (context.field && *context.field == fields[i].name) { active = i; }
        if (!unwritten && !std::ranges::contains(context.written, fields[i].name)) {
            unwritten = i;
        }
    }
    out.label += " }";
    return std::pair{std::move(out), active.value_or(unwritten.value_or(0))};
}

// A field as its struct writes it: `y: i32 = 0`, with its doc
auto written_field(const mod::module_t& owner, const ast::struct_expr::field& field)
    -> field_entry {
    const auto& tree{owner.ast};
    auto        end{tree.end_location_of(field.explicit_type)};
    if (field.default_value) { end = tree.end_location_of(*field.default_value); }
    const source_span span{tree.location_of(field.name), tree.end_location_of(field.name)};
    const auto        doc{tree.doc_for(span)};
    return {
        .text = collapse_whitespace(owner.source_between(tree.location_of(field.name), end)),
        .name = tree.get_as<ast::identifier_expr>(field.name).name,
        .doc  = doc ? std::string{*doc} : std::string{},
    };
}

// The fields of the struct declared where a type's name points
auto named_fields(const mod::module_manager& manager,
                  const mod::module_t&       module,
                  source_location            type_at,
                  const initializer_context& context) -> stdx::option<std::pair<signature, usize>> {
    const auto name{name_at(module, type_at)};
    const auto symbol{name && name->symbol ? current_symbol(manager, *name->symbol) : stdx::none};
    const auto declared{symbol ? statement_of(*symbol) : stdx::none};
    if (!declared || !declared->decl->value) { return stdx::none; }
    const auto& owner{*declared->owner};
    const auto  st{owner.ast.get_as_opt<ast::struct_expr>(*declared->decl->value)};
    if (!st) { return stdx::none; }
    std::vector<field_entry> fields;
    for (const auto& field : st->fields) { fields.emplace_back(written_field(owner, field)); }
    return fields_signature(
        owner.ast.get_as<ast::identifier_expr>(declared->decl->name).name, fields, context);
}

// The fields of a struct type analysis found, as its declaration writes them where it has one
auto typed_fields(const types::type&          type,
                  const types::type_name_map& type_names,
                  const initializer_context& context) -> stdx::option<std::pair<signature, usize>> {
    const auto st{type.get_data().as_opt<types::struct_t>()};
    if (!st) { return stdx::none; }
    std::vector<field_entry> fields;
    for (usize i{0}; i < st->field_names.size(); ++i) {
        if (i < st->ast_fields.size()) {
            fields.emplace_back(written_field(st->enclosing, st->ast_fields[i]));
            continue;
        }
        const auto shown{st->fields[i] ? st->fields[i]->to_string(type_names) : std::string{}};
        fields.emplace_back<field_entry>({.text = fmt::format("{}: {}", st->field_names[i], shown),
                                          .name = st->field_names[i],
                                          .doc  = {}});
    }
    return fields_signature(type.to_string(type_names), fields, context);
}

// A struct initializer's fields: from the type it names, or for `.{` the type it's given
auto initializer_signature(const mod::module_manager&  manager,
                           const types::type_name_map& type_names,
                           const mod::module_t&        module,
                           const initializer_context&  context)
    -> stdx::option<std::pair<signature, usize>> {
    if (context.type_at) {
        if (auto named{named_fields(manager, module, *context.type_at, context)}) { return named; }
    }
    if (!context.anonymous) { return stdx::none; }

    // Analysis typed the initializer itself, or the argument it's given as
    const auto node{expression_at(module, context.open_at)};
    const auto init{node && module.ast.get_as_opt<ast::initializer_expr>(*node)
                        ? module.get_sema_type_opt(*node)
                        : stdx::none};
    if (init) {
        if (auto typed{typed_fields(*init, type_names, context)}) { return typed; }
    }
    if (const auto expected{expected_argument_type(manager, module, context.open_at)}) {
        return typed_fields(*expected, type_names, context);
    }
    return stdx::none;
}

auto to_json(const signature& sig, signature_format format) -> json {
    const auto kind{format.markdown ? "markdown" : "plaintext"};
    auto       parameters = json::array();
    for (usize i{0}; i < sig.parameters.size(); ++i) {
        const auto& [start, end]{sig.parameters[i]};
        json parameter = {{"label",
                           format.label_offsets
                               ? json::array({start, end})
                               : json{std::string{sig.label.substr(start, end - start)}}}};
        if (i < sig.parameter_docs.size() && !sig.parameter_docs[i].empty()) {
            parameter.set("documentation", {{"kind", kind}, {"value", sig.parameter_docs[i]}});
        }
        parameters.push_back(std::move(parameter));
    }
    json out = {{"label", sig.label}, {"parameters", std::move(parameters)}};
    if (!sig.doc.empty()) { out.set("documentation", {{"kind", kind}, {"value", sig.doc}}); }
    return out;
}

// The parameter an argument fills: a variadic tail takes every argument past the named ones
[[nodiscard]] auto active_in(const signature& sig, usize argument) -> usize {
    if (sig.parameters.empty()) { return 0; }
    return std::min(argument, sig.parameters.size() - 1);
}

// The parameter that the argument `at` of the call of what is named at `callee` is for
// `listed` says that the call writes `self` itself, which comes before what it leaves out
[[nodiscard]] auto
parameter_of(const mod::module_t& module, source_location callee, usize at, bool listed) -> usize {
    for (const auto id : module.ast.nodes_of<ast::call_expr>()) {
        const auto left{module.index.left_out(id.get_index())};
        if (left.count == 0) { continue; }
        const auto& call{module.ast.get_as<ast::call_expr>(id)};
        const auto  dot{module.ast.get_as_opt<ast::dot_expr>(call.function)};
        const auto  implicit{module.ast.get_as_opt<ast::implicit_access_expr>(call.function)};
        const ast::node_id name{dot        ? ast::node_id{dot->member}
                                : implicit ? ast::node_id{implicit->member}
                                           : ast::node_id{call.function}};
        if (module.ast.location_of(name) == callee) {
            return at < left.first + (listed ? 1 : 0) ? at : at + left.count;
        }
    }
    return at;
}

} // namespace

auto call_context_at(std::string_view source, source_location target)
    -> stdx::option<call_context> {
    const auto tokens{tokens_before(source, target)};
    const auto open{innermost_open(tokens)};
    if (!open || tokens[open->index].type != token_type_t::LPAREN) { return stdx::none; }

    // `if (`, `while (` and `fn(` aren't calls, and have no name before their `(`
    const auto path{path_before(tokens, open->index)};
    if (path.empty()) { return stdx::none; }

    // `a().b(`: the callee is a member of whatever comes before its `.`
    const auto& first{tokens[path.front()]};
    const auto  before{path.front() > 0 ? stdx::option<const token_t&>{tokens[path.front() - 1]}
                                        : stdx::none};
    const bool  on_value{
        first.type == token_type_t::DOT && before &&
        (before->type == token_type_t::RPAREN || before->type == token_type_t::RBRACKET)};
    stdx::option<source_location> receiver;
    if (path.size() >= 3) { receiver = location_of(tokens[path[path.size() - 3]]); }
    return call_context{
        .callee           = text_of(tokens, path),
        .callee_at        = location_of(tokens[path.back()]),
        .active_parameter = open->commas,
        .receiver_at      = receiver,
        .on_value         = on_value,
    };
}

auto initializer_context_at(std::string_view source, source_location target)
    -> stdx::option<initializer_context> {
    const auto tokens{tokens_before(source, target)};
    const auto open{innermost_open(tokens)};
    if (!open || tokens[open->index].type != token_type_t::LBRACE) { return stdx::none; }
    const auto          path{path_before(tokens, open->index)};
    const bool          anonymous{path.empty() && open->index > 0 &&
                                  tokens[open->index - 1].type == token_type_t::DOT};
    initializer_context out{.open_at = location_of(tokens[open->index])};
    if (anonymous) {
        // `let p: Point = .{` names its type in the annotation
        const auto dot{open->index - 1};
        out.open_at   = location_of(tokens[dot]);
        out.anonymous = true;
        if (dot > 0 && tokens[dot - 1].type == token_type_t::ASSIGN) {
            const auto annotation{path_before(tokens, dot - 1)};
            if (!annotation.empty() && annotation.front() > 0 &&
                tokens[annotation.front() - 1].type == token_type_t::COLON) {
                out.type_at = location_of(tokens[annotation.back()]);
            }
        }
    } else {
        if (path.empty() || tokens[path.back()].type != token_type_t::IDENT) { return stdx::none; }
        // A return type or an impl target before a body isn't a type being initialized
        if (path.front() > 0) {
            const auto before{tokens[path.front() - 1].type};
            if (before == token_type_t::COLON || before == token_type_t::FOR ||
                before == token_type_t::IMPL) {
                return stdx::none;
            }
        }
        out.type_at = location_of(tokens[path.back()]);
    }

    // Every entry starts with a `.name`, which a block's statements don't
    i32   depth{0};
    usize entry{open->index + 1};
    for (usize i{open->index + 1}; i <= tokens.size(); ++i) {
        const bool ends{i == tokens.size() ||
                        (depth == 0 && tokens[i].type == token_type_t::COMMA)};
        if (!ends) {
            const auto type{tokens[i].type};
            if (type == token_type_t::LPAREN || type == token_type_t::LBRACKET ||
                type == token_type_t::LBRACE) {
                ++depth;
            } else if (type == token_type_t::RPAREN || type == token_type_t::RBRACKET ||
                       type == token_type_t::RBRACE) {
                --depth;
            }
            continue;
        }

        const auto size{i - entry};
        if (size > 0 && tokens[entry].type != token_type_t::DOT) { return stdx::none; }
        const bool named{size >= 2 && tokens[entry + 1].type == token_type_t::IDENT};
        if (i == tokens.size()) {
            if (named) { out.field = tokens[entry + 1].slice; }
        } else if (named) {
            out.written.emplace_back(tokens[entry + 1].slice);
        }
        entry = i + 1;
    }
    return out;
}

auto signature_help(const mod::module_manager&  manager,
                    const types::type_name_map& type_names,
                    const mod::module_t&        module,
                    source_location             target,
                    signature_format            format) -> json {
    PROFILE_FUNCTION();
    const std::string_view source{module.source};
    std::vector<signature> signatures;
    usize                  active{0};
    if (const auto call{call_context_at(source, target)}) {
        signatures = call_signatures(manager, type_names, module, *call);
        if (!signatures.empty()) {
            // A call that lists `self` itself leaves out what comes after it
            const auto& sig{signatures.front()};
            const auto  first{sig.parameters.empty()
                                  ? std::string{}
                                  : sig.label.substr(sig.parameters.front().first,
                                                     sig.parameters.front().second -
                                                         sig.parameters.front().first)};
            const bool  listed{first.ends_with("self")};
            const bool  on_self{listed && call->active_parameter == 0};
            active = active_in(
                sig,
                on_self ? 0
                        : parameter_of(module, call->callee_at, call->active_parameter, listed));
        }
    } else if (const auto init{initializer_context_at(source, target)}) {
        if (auto fields{initializer_signature(manager, type_names, module, *init)}) {
            active = fields->second;
            signatures.emplace_back(std::move(fields->first));
        }
    }
    if (signatures.empty()) { return nullptr; }

    auto list = json::array();
    for (const auto& sig : signatures) { list.push_back(to_json(sig, format)); }
    return {
        {"signatures", std::move(list)},
        {"activeSignature", 0},
        {"activeParameter", active},
    };
}

} // namespace ghoti::lsp
