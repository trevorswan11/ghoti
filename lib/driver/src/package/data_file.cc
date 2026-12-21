#include "data_file.hh"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/ast/statement.hh"
#include "compiler/codegen/backend_hooks.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/type.hh"
#include "driver/clap/error.hh"
#include "ghoti/config.h"
#include "support/diagnostic.hh"

namespace ghoti::package {

namespace {

constexpr std::string_view SCHEMA_MODULE{"build"};

// The expression a value was written as, with the `&` or `.some(...)` around it taken off
[[nodiscard]] auto unwrapped(const ast::AST& ast, ast::node_id node) -> ast::node_id {
    while (true) {
        if (const auto reference{ast.get_as_opt<ast::reference_expr>(node)}) {
            node = ast::node_id{reference->rhs};
        } else if (const auto call{ast.get_as_opt<ast::call_expr>(node)};
                   call && call->arguments.size() == 1 &&
                   ast::node_id{call->function}.is<ast::implicit_access_expr>()) {
            const auto argument{call->arguments.front().as_opt<ast::expr_handle>()};
            if (!argument) { return node; }
            node = ast::node_id{*argument};
        } else {
            return node;
        }
    }
}

// Where the value `at` leads to is written, or the nearest value around a filled-in default
[[nodiscard]] auto written_at(const ast::AST& ast, ast::node_id root, gsl::span<const step> at)
    -> ast::node_id {
    auto node{root};
    for (const auto& next : at) {
        const auto inner{unwrapped(ast, node)};
        const auto list{ast.get_as_opt<ast::initializer_expr>(inner)};
        if (!list) { return node; }

        stdx::option<ast::node_id> found;
        usize                      position{0};
        for (const auto& entry : list->initializers) {
            const bool matches{next.visit(
                [&](std::string_view name) {
                    return entry.member &&
                           ast.get_as<ast::identifier_expr>(
                                  ast.get_as<ast::implicit_access_expr>(*entry.member).member)
                                   .name == name;
                },
                [&](usize index) { return !entry.member && position == index; })};
            if (matches) { found.emplace(ast::node_id{entry.value}); }
            if (!entry.member) { ++position; }
        }
        if (!found) { return node; }
        node = *found;
    }
    return node;
}

// The name of a kind of expression data may not hold, for the error that refuses it
[[nodiscard]] auto described(ast::node_kind kind) -> std::string_view {
    using enum ast::node_kind;
    switch (kind) {
    case CALL_EXPRESSION:       return "a call";
    case FUNCTION_EXPRESSION:   return "a function";
    case IDENTIFIER_EXPRESSION: return "a name";
    case DOT_EXPRESSION:        return "a name";
    case BINARY_EXPRESSION:
    case UNARY_EXPRESSION:      return "an operator";
    case IF_EXPRESSION:
    case MATCH_EXPRESSION:      return "a branch";
    case STRUCT_EXPRESSION:
    case UNION_EXPRESSION:
    case ENUM_EXPRESSION:
    case INTERFACE_EXPRESSION:  return "a type declaration";
    default:                    return "this expression";
    }
}

// Reports `node` unless it is data: a literal, `.name`, `.name(x)`, `.{ ... }` or `&.{ ... }`
auto check_literal(const ast::AST& ast, ast::node_id node, std::vector<ast::node_id>& refused)
    -> void {
    using enum ast::node_kind;
    switch (node.get_kind()) {
    case STRING_EXPRESSION:
    case INT_LITERAL_EXPRESSION:
    case BOOL_EXPRESSION:
    case IMPLICIT_ACCESS_EXPRESSION: return;
    case REFERENCE_EXPRESSION:       {
        const ast::node_id inner{ast.get_as<ast::reference_expr>(node).rhs};
        if (!inner.is<ast::initializer_expr>()) { return refused.push_back(node); }
        return check_literal(ast, inner, refused);
    }
    case INITIALIZER_EXPRESSION: {
        const auto& list{ast.get_as<ast::initializer_expr>(node)};
        if (list.object_type) { return refused.push_back(node); }
        for (const auto& entry : list.initializers) {
            if (entry.spread || entry.shorthand) { return refused.push_back(node); }
            check_literal(ast, ast::node_id{entry.value}, refused);
        }
        return;
    }
    case CALL_EXPRESSION: {
        // `.some("text")`: a variant with what it holds
        const auto& call{ast.get_as<ast::call_expr>(node)};
        if (!ast::node_id{call.function}.is<ast::implicit_access_expr>() || call.modifier) {
            return refused.push_back(node);
        }
        for (const auto& argument : call.arguments) {
            const auto value{argument.as_opt<ast::expr_handle>()};
            if (!value) { return refused.push_back(node); }
            check_literal(ast, ast::node_id{*value}, refused);
        }
        return;
    }
    default: refused.push_back(node);
    }
}

} // namespace

auto value::field(std::string_view name) const -> stdx::option<value> {
    const auto fields{data().as_opt<ip::aggregate_value>()};
    const auto shape{type ? type->get_data().as_opt<sema::types::struct_t>() : stdx::none};
    if (!fields || !shape) { return stdx::none; }
    const auto found{std::ranges::find(shape->field_names, name)};
    if (found == shape->field_names.end()) { return stdx::none; }
    const auto index{static_cast<usize>(found - shape->field_names.begin())};
    if (index >= fields->elements.size() || !fields->elements[index]) { return stdx::none; }
    return value{pool, *fields->elements[index], shape->fields[index]};
}

auto value::items() const -> std::vector<value> {
    std::vector<value> out;
    const auto         elements{data().as_opt<ip::aggregate_value>()};
    if (!elements || !type) { return out; }
    stdx::option<const sema::type&> element;
    if (const auto slice{type->get_data().as_opt<sema::types::slice>()}) {
        element.emplace(slice->underlying);
    } else if (const auto array{type->get_data().as_opt<sema::types::array>()}) {
        element.emplace(array->underlying);
    }
    for (const auto& each : elements->elements) {
        if (each) { out.emplace_back(value{pool, *each, element}); }
    }
    return out;
}

auto value::text() const -> std::string {
    const auto held{data().as_opt<std::string>()};
    return held ? *held : std::string{};
}

auto value::flag() const -> bool {
    const auto held{data().as_opt<bool>()};
    return held && *held;
}

auto value::number() const -> stdx::option<u64> {
    return data().visit([](u64 v) -> stdx::option<u64> { return v; },
                        [](i64 v) -> stdx::option<u64> {
                            return v < 0 ? stdx::none : stdx::option<u64>{static_cast<u64>(v)};
                        },
                        [](const auto&) -> stdx::option<u64> { return stdx::none; });
}

auto value::enumerator() const -> std::string_view {
    if (const auto named{data().as_opt<ip::enum_value>()}) { return named->name; }
    const auto shape{type ? type->get_data().as_opt<sema::types::enum_t>() : stdx::none};
    const auto ordinal{
        data().visit([](i64 v) -> stdx::option<usize> { return static_cast<usize>(v); },
                     [](u64 v) -> stdx::option<usize> { return static_cast<usize>(v); },
                     [](const auto&) -> stdx::option<usize> { return stdx::none; })};
    if (!shape || !ordinal || *ordinal >= shape->variant_names.size()) { return {}; }
    return shape->variant_names[*ordinal];
}

auto value::variant() const -> std::pair<std::string_view, stdx::option<value>> {
    const auto held{data().as_opt<ip::union_value>()};
    const auto shape{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
    if (!held || !shape) { return {}; }
    const auto found{std::ranges::find(shape->field_names, held->active_field)};
    if (found == shape->field_names.end() || held->payload.empty()) {
        return {held->active_field, stdx::none};
    }
    return {held->active_field,
            value{pool,
                  held->payload.front(),
                  shape->fields[static_cast<usize>(found - shape->field_names.begin())]}};
}

auto value::some() const -> stdx::option<value> {
    const auto held{data().as_opt<ip::union_value>()};
    const auto shape{type ? type->get_data().as_opt<sema::types::union_t>() : stdx::none};
    if (!held || !shape || held->active_field != "some" || held->payload.empty()) {
        return stdx::none;
    }
    const auto found{std::ranges::find(shape->field_names, held->active_field)};
    if (found == shape->field_names.end()) { return stdx::none; }
    return value{pool,
                 held->payload.front(),
                 shape->fields[static_cast<usize>(found - shape->field_names.begin())]};
}

auto value::text_of(std::string_view name) const -> std::string {
    const auto named{field(name)};
    return named ? named->text() : std::string{};
}

auto value::optional_text(std::string_view name) const -> std::string {
    const auto named{field(name)};
    const auto held{named ? named->some() : stdx::none};
    return held ? held->text() : std::string{};
}

auto value::texts_of(std::string_view name) const -> std::vector<std::string> {
    std::vector<std::string> out;
    const auto               named{field(name)};
    for (const auto& each : named ? named->items() : std::vector<value>{}) {
        out.emplace_back(each.text());
    }
    return out;
}

data_file::data_file(data_kind kind, std::ostream& error_stream)
    : kind_{kind}, error_stream_{error_stream}, manager_{loader_},
      ctx_{manager_, error_stream, true, codegen::llvm_backend_hooks()} {}

auto data_file::check_shape(sema::diagnostics& found) const -> stdx::option<shape> {
    const auto& module{*module_};
    const auto& ast{module.ast};
    const auto  refuse_at{[&](ast::node_id at, std::string message) {
        found.emplace_back(std::move(message), sema::error::MANIFEST_NOT_DATA, ast.location_of(at));
    }};

    stdx::option<shape> declared;
    bool                imported{false};
    for (const auto root : ast.get_roots()) {
        if (const auto import{ast.get_as_opt<ast::import_stmt>(root)}) {
            const auto library{ast.get_as_opt<ast::identifier_expr>(ast::node_id{import->payload})};
            if (!library || library->name != SCHEMA_MODULE || import->alias ||
                import->is_c_header || import->attributes || ast::import_stmt::is_public(root)) {
                refuse_at(root,
                          fmt::format("{} imports only 'build' via 'import build;'", kind_.file));
            }
            imported = true;
            continue;
        }

        const auto decl{ast.get_as_opt<ast::decl_stmt>(root)};
        const bool is_named{decl &&
                            ast.get_as<ast::identifier_expr>(decl->name).name == kind_.name};
        if (!is_named || declared) {
            refuse_at(root,
                      fmt::format("{} declares 'pub const {}: {}' and nothing else",
                                  kind_.file,
                                  kind_.name,
                                  kind_.type));
            continue;
        }
        const bool constant{decl->has_modifier(ast::decl_modifiers::COMPTIME) &&
                            !decl->has_modifier(ast::decl_modifiers::LET) &&
                            decl->has_modifier(ast::decl_modifiers::PUBLIC)};
        const bool typed{decl->explicit_type &&
                         module.source_of(*decl->explicit_type) == kind_.type};
        if (!constant || !typed || !decl->value || decl->extern_target || decl->attributes) {
            refuse_at(root,
                      fmt::format("{} is declared 'pub const {}: {} = .{{ ... }};'",
                                  kind_.subject,
                                  kind_.name,
                                  kind_.type));
            continue;
        }
        declared.emplace(shape{.declaration = root, .value = ast::node_id{*decl->value}});
    }

    if (declared) {
        std::vector<ast::node_id> refused;
        check_literal(ast, declared->value, refused);
        for (const auto node : refused) {
            refuse_at(node,
                      fmt::format("{} is data, which {} is not: write the value itself",
                                  kind_.file,
                                  described(node.get_kind())));
        }
    } else if (found.empty()) {
        found.emplace_back(
            fmt::format("{} declares 'pub const {}: {}'", kind_.file, kind_.name, kind_.type),
            sema::error::INVALID_MANIFEST,
            source_location{});
    }
    if (!imported && found.empty()) {
        found.emplace_back(fmt::format("{} starts with 'import build;'", kind_.file),
                           sema::error::INVALID_MANIFEST,
                           source_location{});
    }
    return found.empty() ? declared : stdx::none;
}

auto data_file::read(const std::filesystem::path& path) -> stdx::result<void, clap::error> {
    const auto loaded{manager_.try_get_file_module(path)};
    if (!loaded) {
        return clap::fatal(error_stream_,
                           loaded.error().get_message().value_or(GHOTI_UNKNOWN_ERROR),
                           kind_.failure);
    }
    module_.emplace(**loaded);
    if (module_->is_errored()) { return failed(); }

    // Nothing but data may be written, which is checked before anything is evaluated
    sema::diagnostics not_data;
    found_ = check_shape(not_data);
    if (!found_) {
        module_->absorb_sema_diagnostics(std::move(not_data));
        return failed();
    }
    return {};
}

auto data_file::evaluate(const std::function<void(const value&)>& use)
    -> stdx::result<void, clap::error> {
    auto& module{*module_};
    auto  lowered{sema::astgen::lower_reachable(
        module, {.cfg = sema::cfg_context::from(ctx_), .modules = manager_})};
    bool  lowering_failed{false};
    for (auto& item : lowered) {
        if (item.result.diagnostics.empty()) { continue; }
        lowering_failed = true;
        item.source->absorb_sema_diagnostics(std::move(item.result.diagnostics));
    }
    if (lowering_failed || manager_.any_errored()) { return failed(); }

    auto out{sema::analyze(ctx_, {.root = &module, .modules = lowered}, {.check_all = true})};
    if (!out.diagnostics.empty()) {
        module.absorb_sema_diagnostics(std::move(out.diagnostics));
        return failed();
    }
    const auto evaluated{out.root_values.find(kind_.name)};
    if (evaluated == out.root_values.end()) {
        refuse(found_->declaration,
               sema::error::INVALID_MANIFEST,
               fmt::format("{} could not be evaluated at compile time", kind_.subject));
        return failed();
    }

    const auto& pool{ctx_.pool.intern()};
    use(value{&pool, evaluated->second, pool.value_at(evaluated->second).type});
    return {};
}

auto data_file::written(gsl::span<const step> at) const -> ast::node_id {
    return written_at(module_->ast, found_->value, at);
}

auto data_file::refuse(ast::node_id at, sema::error code, std::string message) -> void {
    sema::diagnostics list;
    list.emplace_back(std::move(message), code, module_->ast.location_of(at));
    module_->absorb_sema_diagnostics(std::move(list));
}

auto data_file::failed() -> stdx::err<clap::error> {
    manager_.print_all_diagnostics(error_stream_);
    return stdx::err{kind_.failure};
}

auto data_file::settle(std::vector<problem> problems) -> stdx::result<void, clap::error> {
    if (problems.empty()) { return {}; }
    for (auto& each : problems) { refuse(written(each.at), each.code, std::move(each.message)); }
    return failed();
}

} // namespace ghoti::package
