#include <algorithm>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <stdx/option.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/std_names.hh"

namespace ghoti::sema {

auto std_path_of(std::string_view name) noexcept -> stdx::option<std::string_view> {
    const auto found{std::ranges::find(STD_REEXPORTED_TYPE_NAMES, name, &std_name::builtin)};
    if (found == STD_REEXPORTED_TYPE_NAMES.end()) { return stdx::none; }
    return found->std_path;
}

auto imports_library(const mod::module_t& module, std::string_view name) -> bool {
    return std::ranges::any_of(module.ast.get_roots(), [&](ast::node_id id) {
        const auto import_node{module.ast.get_as_opt<ast::import_stmt>(id)};
        if (!import_node) { return false; }
        const auto library{module.ast.get_as_opt<ast::identifier_expr>(import_node->payload)};
        return library && library->name == name;
    });
}

auto builtin_display_name(const mod::module_t& module, std::string_view name) -> std::string {
    if (const auto path{std_path_of(name)}; path && imports_library(module, "std")) {
        return std::string{*path};
    }
    return fmt::format("builtin.{}", name);
}

} // namespace ghoti::sema
