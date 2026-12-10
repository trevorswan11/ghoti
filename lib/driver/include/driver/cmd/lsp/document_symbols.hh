#pragma once

#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// There's no dedicated Union kind, so unions map to Struct
// LSP's `SymbolKind`
enum class symbol_kind : i32 {
    MODULE         = 2,
    NAMESPACE      = 3,
    CLASS          = 5,
    METHOD         = 6,
    FIELD          = 8,
    ENUM           = 10,
    INTERFACE      = 11,
    FUNCTION       = 12,
    VARIABLE       = 13,
    CONSTANT       = 14,
    ENUM_MEMBER    = 22,
    STRUCT         = 23,
    TYPE_PARAMETER = 26,
};

// Classifies a top-level decl_stmt for both document and workspace symbol responses
[[nodiscard]] auto symbol_kind_of(const mod::module_t& module, const ast::decl_stmt& decl)
    -> symbol_kind;

// Builds a flat, top-level-only `DocumentSymbol[]` outline of a module
[[nodiscard]] auto document_symbols(const mod::module_t& module) -> json;

} // namespace ghoti::lsp
