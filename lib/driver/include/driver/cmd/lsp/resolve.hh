#pragma once

#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// Whether `c` can be part of an identifier
[[nodiscard]] auto is_word_char(char c) -> bool;

// `a.b.c` as its names, none for any other expression
[[nodiscard]] auto path_of(const ast::AST& tree, ast::node_id expr)
    -> stdx::option<std::vector<std::string_view>>;

// A written type's names when it's a plain path like `T` or `std.cmp.Comparable`
[[nodiscard]] auto type_path_of(const ast::AST& tree, ast::explicit_type_id type)
    -> stdx::option<std::vector<std::string_view>>;

// A top-level declaration with the module that holds it
struct found_declaration {
    gsl::not_null<const mod::module_t*>  owner;
    gsl::not_null<const ast::decl_stmt*> decl;
};

// Resolves `path` from `from`'s top level via `builtin`, imports, and aliases (syntax-only)
[[nodiscard]] auto resolve_declaration(const mod::module_manager&        manager,
                                       const mod::module_t&              from,
                                       gsl::span<const std::string_view> path)
    -> stdx::option<found_declaration>;

// The module `import_node` brings in, if it's loaded
[[nodiscard]] auto imported_module(const mod::module_manager& manager,
                                   const mod::module_t&       from,
                                   const ast::import_stmt&    import_node)
    -> stdx::option<const mod::module_t&>;

// The declaration statement `symbol` names, with the module that holds it
[[nodiscard]] auto statement_of(const sema::index::symbol_ref& symbol)
    -> stdx::option<found_declaration>;

// Function named by an alias via the index, reaching targets syntax alone misses (e.g., `@cfg`)
[[nodiscard]] auto aliased_function(const found_declaration& alias)
    -> stdx::option<found_declaration>;

// Interface in `owner` declaring `member`'s name, wherever written (e.g., in a constructor)
[[nodiscard]] auto interface_holding(const mod::module_t& owner, ast::node_id member)
    -> stdx::option<const ast::interface_expr&>;

} // namespace ghoti::lsp
