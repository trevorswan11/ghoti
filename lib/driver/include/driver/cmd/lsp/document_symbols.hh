#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "driver/cmd/lsp/json.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// LSP's `SymbolKind` (Unions map to Structs)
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

// Classifies a declaration by what its value is, for document and workspace symbols
[[nodiscard]] auto symbol_kind_of(const mod::module_t& module, const ast::decl_stmt& decl)
    -> symbol_kind;

// One entry of a module's outline and what it holds
struct outline_node {
    std::string               name;
    symbol_kind               kind;
    std::string               detail;
    source_span               whole;
    source_span               named;
    bool                      deprecated{false};
    std::vector<outline_node> children;
};

// Decls, impls, tests, imports, and type's fields' variants, members and requirements
[[nodiscard]] auto outline_of(const mod::module_t& module) -> std::vector<outline_node>;

// The outline as `DocumentSymbol[]`
[[nodiscard]] auto document_symbols(const mod::module_t& module) -> json;
// The outline as flat `SymbolInformation[]`, for a client that takes no hierarchy
[[nodiscard]] auto flat_document_symbols(const mod::module_t& module, std::string_view uri) -> json;

} // namespace ghoti::lsp
