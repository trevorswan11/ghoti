#include "driver/cmd/lsp/workspace_symbols.hh"

#include <cctype>
#include <string>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "driver/cmd/lsp/document_symbols.hh"

namespace ghoti::lsp {

auto module_workspace_symbols(const mod::module_t& module) -> std::vector<workspace_symbol_entry> {
    PROFILE_FUNCTION();
    std::vector<workspace_symbol_entry> out;

    for (const auto root_id : module.ast) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root_id)};
        if (!decl || decl->is_synthesized) { continue; }
        const auto name_ident{module.ast.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name_ident) { continue; }

        out.emplace_back<workspace_symbol_entry>({
            .name  = std::string{name_ident->name},
            .kind  = symbol_kind_of(module, *decl),
            .range = {module.ast.location_of(decl->name), module.ast.end_location_of(decl->name)},
        });
    }

    return out;
}

} // namespace ghoti::lsp
