#include "driver/cmd/lsp/document_symbols.hh"

#include <string>
#include <utility>

#include <nlohmann/json.hpp>
#include <stdx/profiler.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

auto symbol_kind_of(const mod::module_t& module, const ast::decl_stmt& decl) -> symbol_kind {
    if (decl.value) {
        if (module.ast.get_as_opt<ast::function_expr>(*decl.value)) {
            return symbol_kind::FUNCTION;
        }
        if (module.ast.get_as_opt<ast::enum_expr>(*decl.value)) { return symbol_kind::ENUM; }
        if (module.ast.get_as_opt<ast::struct_expr>(*decl.value) ||
            module.ast.get_as_opt<ast::union_expr>(*decl.value)) {
            return symbol_kind::STRUCT;
        }
    }
    return decl.has_modifier(ast::decl_modifiers::MUT) ? symbol_kind::VARIABLE
                                                       : symbol_kind::CONSTANT;
}

auto document_symbols(const mod::module_t& module) -> nlohmann::json {
    PROFILE_FUNCTION();
    auto out = nlohmann::json::array();

    for (const auto root_id : module.ast) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root_id)};
        if (!decl || decl->is_synthesized) { continue; }
        const auto name_ident{module.ast.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name_ident) { continue; }

        const source_span full_span{module.ast.location_of(root_id),
                                    module.ast.end_location_of(root_id)};
        const source_span name_span{module.ast.location_of(decl->name),
                                    module.ast.end_location_of(decl->name)};
        out.push_back({
            {"name", std::string{name_ident->name}},
            {"kind", std::to_underlying(symbol_kind_of(module, *decl))},
            {"range", range_of(full_span, module.source)},
            {"selectionRange", range_of(name_span, module.source)},
        });
    }
    return out;
}

} // namespace ghoti::lsp
