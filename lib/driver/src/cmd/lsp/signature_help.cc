#include "driver/cmd/lsp/signature_help.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/declaration.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/builtins.hh"
#include "compiler/syntax/keywords.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// A signature as LSP shows it: the whole label and each parameter's part of it
struct signature {
    std::string                          label;
    std::vector<std::pair<usize, usize>> parameters;
    std::string                          doc;
};

// The location of byte `offset` in `source`
auto location_at(std::string_view source, usize offset) -> source_location {
    usize line{0};
    usize line_start{0};
    for (usize i{0}; i < offset && i < source.size(); ++i) {
        if (source[i] == '\n') {
            ++line;
            line_start = i + 1;
        }
    }
    return {line, offset - line_start};
}

// `name(a, b): R` from parameter texts, recording where each one sits in the label
auto build_signature(std::string_view                name,
                     const std::vector<std::string>& params,
                     std::string_view                returns) -> signature {
    signature out{.label = fmt::format("{}(", name), .parameters = {}, .doc = {}};
    for (usize i{0}; i < params.size(); ++i) {
        if (i > 0) { out.label += ", "; }
        const auto start{out.label.size()};
        out.label += params[i];
        out.parameters.emplace_back(start, out.label.size());
    }
    out.label += fmt::format("): {}", returns);
    return out;
}

// The signature a function declaration wrote, read from its syntax
auto written_signature(const found_declaration& found) -> stdx::option<signature> {
    const auto& owner{*found.owner};
    const auto& tree{owner.ast};
    const auto  fn{tree.get_as_opt<ast::function_expr>(*found.decl->value)};
    const auto  name{tree.get_as_opt<ast::identifier_expr>(found.decl->name)};
    if (!fn || !name) { return stdx::none; }

    std::vector<std::string> params;
    if (fn->self) {
        const auto self_name{tree.get_as_opt<ast::identifier_expr>(fn->self->name)};
        params.emplace_back(fmt::format(
            "{}{}", fn->self->modifier.is_ref() ? "&" : "", self_name ? self_name->name : "self"));
    }
    for (const auto& param : fn->parameters) {
        auto end{tree.end_location_of(param.name)};
        if (param.default_value) {
            end = tree.end_location_of(*param.default_value);
        } else if (param.explicit_type) {
            end = tree.end_location_of(*param.explicit_type);
        }
        params.emplace_back(fmt::format(
            "{}{}",
            param.is_comptime_written ? "comptime " : "",
            collapse_whitespace(owner.source_between(tree.location_of(param.name), end))));
    }
    if (fn->variadic) { params.emplace_back("..."); }

    auto out{build_signature(name->name, params, owner.source_of(fn->explicit_return_type))};
    const source_span name_span{tree.location_of(found.decl->name),
                                tree.end_location_of(found.decl->name)};
    if (const auto doc{tree.doc_for(name_span)}) { out.doc = std::string{*doc}; }
    return out;
}

// The signature of the analyzed callable named at `at`, from its type
auto analyzed_signature(const mod::module_t&       module,
                        const sema::type_name_map& type_names,
                        source_location            at) -> stdx::option<signature> {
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

    const auto               declaration{sema::declaration_at(module, *id)};
    const auto               names{declaration ? sema::callable_params(*declaration) : stdx::none};
    std::vector<std::string> params;
    for (usize i{0}; i < fn->params.size(); ++i) {
        const auto type_text{fn->params[i]->to_string(type_names)};
        if (!names || names->size() != fn->params.size()) {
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
    return build_signature(ident->name, params, fn->return_type.to_string(type_names));
}

// A builtin's signature from the builtin table, its parameters cut at the top-level commas
auto builtin_signature(std::string_view name) -> stdx::option<signature> {
    const auto doc{syntax::builtin_doc_of(name)};
    if (!doc) { return stdx::none; }
    signature out{
        .label = std::string{doc->signature}, .parameters = {}, .doc = std::string{doc->doc}};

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

    return out;
}

} // namespace

auto call_context_at(std::string_view source, source_location target)
    -> stdx::option<call_context> {
    // Walk back to the `(` that's still open, counting the commas between it and the cursor
    usize at{offset_of(source, target)};
    usize commas{0};
    i32   depth{0};
    while (at > 0) {
        const char c{source[--at]};
        if (c == ')' || c == ']' || c == '}') {
            ++depth;
        } else if (c == '[' || c == '{') {
            if (depth == 0) { return stdx::none; }
            --depth;
        } else if (c == '(') {
            if (depth == 0) { break; }
            --depth;
        } else if (c == ',' && depth == 0) {
            ++commas;
        } else if (c == ';' && depth == 0) {
            return stdx::none;
        }
        if (at == 0) { return stdx::none; }
    }
    // The callee is the path written right before the `(`
    auto end{at};
    while (end > 0 && (source[end - 1] == ' ' || source[end - 1] == '\t')) { --end; }
    auto start{end};
    while (start > 0 && (is_word_char(source[start - 1]) || source[start - 1] == '.')) { --start; }
    // A builtin is called by its `@name`
    if (start > 0 && start < end && source[start - 1] == '@') { --start; }
    const auto callee{stdx::string::substr(source, start, end - start)};
    if (callee.empty() || callee.front() == '.' || callee.back() == '.') { return stdx::none; }

    // `if (`, `while (` and `fn(` aren't calls
    if (std::ranges::any_of(syntax::ALL_KEYWORDS,
                            [&](const auto& keyword) { return keyword.name == callee; })) {
        return stdx::none;
    }

    const auto last_dot{callee.rfind('.')};
    const auto name_start{last_dot == std::string_view::npos ? start : start + last_dot + 1};
    return call_context{
        .callee           = callee,
        .callee_at        = location_at(source, name_start),
        .active_parameter = commas,
    };
}

auto signature_help(const mod::module_manager& manager,
                    const sema::type_name_map& type_names,
                    const mod::module_t&       module,
                    source_location            target) -> json {
    PROFILE_FUNCTION();
    const auto context{call_context_at(std::string_view{module.source}, target)};
    if (!context) { return nullptr; }

    // A declaration the path names reads best as written; a method on a value needs its type
    std::vector<std::string_view> path;
    for (usize from{0}; from <= context->callee.size();) {
        const auto dot{std::min(context->callee.find('.', from), context->callee.size())};
        path.emplace_back(stdx::string::substr(context->callee, from, dot - from));
        from = dot + 1;
    }
    stdx::option<signature> found;
    if (context->callee.starts_with('@')) {
        found = builtin_signature(context->callee);
    } else if (const auto decl{resolve_declaration(manager, module, path)};
               decl && decl->decl->value) {
        found = written_signature(*decl);
    }
    if (!found) { found = analyzed_signature(module, type_names, context->callee_at); }
    if (!found) { return nullptr; }

    auto parameters = json::array();
    for (const auto& [start, end] : found->parameters) {
        parameters.push_back({{"label", json::array({start, end})}});
    }
    json sig = {{"label", found->label}, {"parameters", std::move(parameters)}};
    if (!found->doc.empty()) {
        sig.set("documentation", {{"kind", "markdown"}, {"value", found->doc}});
    }

    const auto active{found->parameters.empty()
                          ? usize{0}
                          : std::min(context->active_parameter, found->parameters.size() - 1)};
    return {
        {"signatures", json::array({std::move(sig)})},
        {"activeSignature", 0},
        {"activeParameter", active},
    };
}

} // namespace ghoti::lsp
