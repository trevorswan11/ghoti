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
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/declaration.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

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
    return {first.slice.data(),
            static_cast<usize>(last.slice.data() + last.slice.size() - first.slice.data())};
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
        params.emplace_back(fmt::format(
            "{}{}",
            param.is_comptime_written ? "comptime " : "",
            collapse_whitespace(owner.source_between(tree.location_of(param.name), end))));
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

// The signature an interface writes for the member `symbol` declares
auto interface_signature(const sema::index::symbol_ref& symbol, bool receiver_passed)
    -> stdx::option<signature> {
    const auto& owner{*symbol.owner};
    const auto& table{owner.index.symbols()};
    const auto  member{table.find(symbol.name)};
    const auto  holder{member ? table.container(*member) : stdx::none};
    const auto  decl{holder && holder->decl ? owner.ast.get_as_opt<ast::decl_stmt>(*holder->decl)
                                            : stdx::none};
    const auto  iface{decl && decl->value ? owner.ast.get_as_opt<ast::interface_expr>(*decl->value)
                                          : stdx::none};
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
auto analyzed_signature(const mod::module_t&       module,
                        const sema::type_name_map& type_names,
                        source_location            at,
                        bool                       receiver_passed) -> stdx::option<signature> {
    const auto id{identifier_at(module, at)};
    if (!id) { return stdx::none; }
    const auto type{module.get_sema_type_opt(*id)};
    const auto ident{module.ast.get_as_opt<ast::identifier_expr>(*id)};
    if (!type || !ident) { return stdx::none; }
    gsl::not_null<const sema::type*> target{&*type};
    if (const auto closure{target->get_data().as_opt<sema::types::closure_t>()}) {
        target = &closure->signature;
    }
    const auto fn{target->get_data().as_opt<sema::types::function>()};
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
    return type->get_kind() != sema::type_kind::TYPE &&
           !type->get_data().is<sema::types::module_t>();
}

// The signatures the call could mean: the declaration's own first, then the interface member an
// impl method implements, then a generic's instance as analysis typed it
auto call_signatures(const mod::module_manager& manager,
                     const sema::type_name_map& type_names,
                     const mod::module_t&       module,
                     const call_context&        context) -> std::vector<signature> {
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
    // A generic's instance shows what its arguments were inferred as
    const auto fn{declared ? declared_function(*declared) : stdx::none};
    const bool generic{fn && std::ranges::any_of(fn->parameters, [](const auto& param) {
                           return param.is_comptime_written;
                       })};
    if (!declared || generic) {
        add(analyzed_signature(module, type_names, context.callee_at, receiver));
    }
    return found;
}

// A struct's fields as an initializer's signature: `Point{ x: i32, y: i32 = 0 }`
auto initializer_signature(const mod::module_manager& manager,
                           const mod::module_t&       module,
                           const initializer_context& context)
    -> stdx::option<std::pair<signature, usize>> {
    const auto name{name_at(module, context.type_at)};
    const auto symbol{name && name->symbol ? current_symbol(manager, *name->symbol) : stdx::none};
    const auto declared{symbol ? statement_of(*symbol) : stdx::none};
    if (!declared || !declared->decl->value) { return stdx::none; }
    const auto& owner{*declared->owner};
    const auto& tree{owner.ast};
    const auto  st{tree.get_as_opt<ast::struct_expr>(*declared->decl->value)};
    if (!st || st->fields.empty()) { return stdx::none; }

    signature out{
        .label = fmt::format("{}{{ ", tree.get_as<ast::identifier_expr>(declared->decl->name).name),
        .parameters     = {},
        .parameter_docs = {},
        .doc            = {}};
    stdx::option<usize> active;
    stdx::option<usize> unwritten;
    for (usize i{0}; i < st->fields.size(); ++i) {
        const auto& field{st->fields[i]};
        const auto  field_name{tree.get_as<ast::identifier_expr>(field.name).name};
        if (i > 0) { out.label += ", "; }
        const auto start{out.label.size()};
        auto       end{tree.end_location_of(field.explicit_type)};
        if (field.default_value) { end = tree.end_location_of(*field.default_value); }
        out.label += collapse_whitespace(owner.source_between(tree.location_of(field.name), end));
        out.parameters.emplace_back(start, out.label.size());
        const source_span span{tree.location_of(field.name), tree.end_location_of(field.name)};
        const auto        doc{tree.doc_for(span)};
        out.parameter_docs.emplace_back(doc ? std::string{*doc} : std::string{});

        if (context.field && *context.field == field_name) { active = i; }
        if (!unwritten && !std::ranges::contains(context.written, field_name)) { unwritten = i; }
    }
    out.label += " }";
    return std::pair{std::move(out), active.value_or(unwritten.value_or(0))};
}

auto to_json(const signature& sig) -> json {
    auto parameters = json::array();
    for (usize i{0}; i < sig.parameters.size(); ++i) {
        const auto& [start, end]{sig.parameters[i]};
        json parameter = {{"label", json::array({start, end})}};
        if (i < sig.parameter_docs.size() && !sig.parameter_docs[i].empty()) {
            parameter.set("documentation",
                          {{"kind", "markdown"}, {"value", sig.parameter_docs[i]}});
        }
        parameters.push_back(std::move(parameter));
    }
    json out = {{"label", sig.label}, {"parameters", std::move(parameters)}};
    if (!sig.doc.empty()) { out.set("documentation", {{"kind", "markdown"}, {"value", sig.doc}}); }
    return out;
}

// The parameter an argument fills: a variadic tail takes every argument past the named ones
[[nodiscard]] auto active_in(const signature& sig, usize argument) -> usize {
    if (sig.parameters.empty()) { return 0; }
    return std::min(argument, sig.parameters.size() - 1);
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
    const auto path{path_before(tokens, open->index)};
    if (path.empty() || tokens[path.back()].type != token_type_t::IDENT) { return stdx::none; }

    // A return type or an impl target before a body isn't a type being initialized
    if (path.front() > 0) {
        const auto before{tokens[path.front() - 1].type};
        if (before == token_type_t::COLON || before == token_type_t::FOR ||
            before == token_type_t::IMPL) {
            return stdx::none;
        }
    }

    // Every entry starts with a `.name`, which a block's statements don't
    initializer_context out{.type_at = location_of(tokens[path.back()])};
    i32                 depth{0};
    usize               entry{open->index + 1};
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

auto signature_help(const mod::module_manager& manager,
                    const sema::type_name_map& type_names,
                    const mod::module_t&       module,
                    source_location            target) -> json {
    PROFILE_FUNCTION();
    const std::string_view source{module.source};
    std::vector<signature> signatures;
    usize                  active{0};
    if (const auto call{call_context_at(source, target)}) {
        signatures = call_signatures(manager, type_names, module, *call);
        if (!signatures.empty()) { active = active_in(signatures.front(), call->active_parameter); }
    } else if (const auto init{initializer_context_at(source, target)}) {
        if (auto fields{initializer_signature(manager, module, *init)}) {
            active = fields->second;
            signatures.emplace_back(std::move(fields->first));
        }
    }
    if (signatures.empty()) { return nullptr; }

    auto list = json::array();
    for (const auto& sig : signatures) { list.push_back(to_json(sig)); }
    return {
        {"signatures", std::move(list)},
        {"activeSignature", 0},
        {"activeParameter", active},
    };
}

} // namespace ghoti::lsp
