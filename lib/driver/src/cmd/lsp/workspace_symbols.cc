#include "driver/cmd/lsp/workspace_symbols.hh"

#include <cctype>
#include <string>
#include <string_view>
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

auto fuzzy_score(std::string_view name, std::string_view query) -> stdx::option<i64> {
    constexpr i64 EXACT{100};
    constexpr i64 AT_START{8};
    constexpr i64 AT_WORD{6};
    constexpr i64 ADJACENT{4};

    const auto lower{[](char c) { return stdx::string::to_lower(c); }};
    const auto starts_word{[&](usize i) {
        if (i == 0) { return true; }
        const auto prev{static_cast<unsigned char>(name[i - 1])};
        const auto here{static_cast<unsigned char>(name[i])};
        return prev == '_' || prev == '.' || (std::islower(prev) != 0 && std::isupper(here) != 0);
    }};

    i64   score{0};
    usize at{0};
    usize previous{0};
    for (usize q{0}; q < query.size(); ++q) {
        while (at < name.size() && lower(name[at]) != lower(query[q])) { ++at; }
        if (at == name.size()) { return stdx::none; }
        if (at == 0) {
            score += AT_START;
        } else if (starts_word(at)) {
            score += AT_WORD;
        }
        if (q > 0 && at == previous + 1) { score += ADJACENT; }
        previous = at++;
    }

    // Of names matching alike, a shorter one leaves less unmatched
    if (name.size() == query.size()) { score += EXACT; }
    return score - static_cast<i64>(name.size() - query.size());
}

} // namespace ghoti::lsp
