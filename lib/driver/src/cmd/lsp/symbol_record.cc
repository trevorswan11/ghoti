#include "driver/cmd/lsp/symbol_record.hh"

#include <string>
#include <string_view>

#include <stdx/option.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/syntax/token_type.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The `@[deprecated]` message a declaration carries, empty when it gives none
[[nodiscard]] auto deprecation_of(const mod::module_t& m, const ast::decl_stmt& decl)
    -> stdx::option<std::string> {
    if (!decl.attributes) { return stdx::none; }
    const auto deprecated{decl.attributes->find(ast::attribute_kind::DEPRECATED)};
    if (!deprecated) { return stdx::none; }
    if (deprecated->args.empty()) { return std::string{}; }
    const auto message{m.ast.get_as_opt<ast::string_expr>(deprecated->args.front())};
    return std::string{message ? message->value : std::string_view{}};
}

} // namespace

auto record_of(const sema::index::symbol_ref& symbol) -> stdx::option<symbol_record> {
    const auto& m{*symbol.owner};
    const auto& table{m.index.symbols()};
    const auto  declared{table.find(symbol.name)};
    if (!declared) { return stdx::none; }

    const source_span span{m.ast.location_of(symbol.name), m.ast.end_location_of(symbol.name)};
    const auto        holder{table.container(*declared)};
    symbol_record     record{
        .name      = m.ast.get_as<ast::identifier_expr>(symbol.name).name,
        .kind      = declared->kind,
        .type      = m.get_sema_type_opt(symbol.name),
        .value     = m.index.value_of(symbol.name),
        .doc       = m.ast.doc_for(span),
        .container = holder ? table.path_of(m, *holder) : std::string{},
        // A field's or an interface method's publicity is its name's token
        .is_public = symbol.name.get_token_type() == syntax::token_type_t::PUBLIC,
    };
    if (const auto decl{declared->decl ? m.ast.get_as_opt<ast::decl_stmt>(*declared->decl)
                                       : stdx::none}) {
        record.deprecation = deprecation_of(m, *decl);
        record.is_public   = decl->has_modifier(ast::decl_modifiers::PUBLIC);
    }
    return record;
}

} // namespace ghoti::lsp
