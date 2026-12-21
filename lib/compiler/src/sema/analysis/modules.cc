#include "modules.hh"

#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "attributes.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/fixes.hh"
#include "compiler/sema/uir/uir.hh"
#include "decls.hh"
#include "index.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::analysis {

auto comp::modules::import_target(const unit& u, import_id import, std::string_view name)
    -> result<operand> {
    const auto& info{u.uir->import_at(import)};
    // An import that didn't load was reported by the loader
    if (!info.path) { return stdx::err{stop::POISON}; }
    for (const auto& target : c_.units()) {
        if (target.source->path == *info.path) { return module_ref{&target, name}; }
    }

    // The program lowers every module its imports load
    UNREACHABLE("an import's module is one of the program's units");
}

auto comp::modules::prelude_module() -> stdx::option<module_ref> {
    if (!c_.prelude_unit_) { return stdx::none; }
    return module_ref{c_.units_[*c_.prelude_unit_], "builtin"};
}

auto comp::modules::module_member(const module_ref& m,
                                  std::string_view  name,
                                  const unit&       user,
                                  const source&     src) -> result<operand> {
    const auto& target{*m.target};
    const auto& uir{*target.uir};
    for (const auto decl : uir.root_namespace().decls) {
        const auto& d{uir.decl_at(decl)};
        if (uir.string(d.name) != name) { continue; }
        if (target.index != user.index && !d.has(decl_flags::PUBLIC)) {
            // The declaration is in another file, which is where `pub` goes
            std::vector<diagnostic_fix> fixes;
            const auto written{d.node ? target.source->ast.get_as_opt<ast::decl_stmt>(*d.node)
                                      : stdx::none};
            if (auto fix{written
                             ? sema::public_fix(*target.source, ast::node_id{written->name}, name)
                             : stdx::none}) {
                fixes.emplace_back(std::move(*fix));
            }
            return c_.report(user,
                             src,
                             sema::error::ILLEGAL_PRIVATE_ACCESS,
                             fmt::format("Symbol '{}' is private to module '{}'", name, m.name),
                             stdx::none,
                             std::move(fixes));
        }

        // A use from another module is located at the declaration it reaches
        return comp::decls{c_}.analyze_decl(
            target, decl, target.index == user.index ? src : source{*d.node});
    }

    // The declarations `user` could have named instead
    std::vector<std::string_view> candidates;
    for (const auto decl : uir.root_namespace().decls) {
        const auto& d{uir.decl_at(decl)};
        if (target.index == user.index || d.has(decl_flags::PUBLIC)) {
            candidates.emplace_back(uir.string(d.name));
        }
    }
    const auto node{src.as_opt<ast::node_id>()};
    auto       help{node ? sema::spelling_help_for(
                               name, sema::name_span_of(user.source->ast, *node), candidates)
                         : sema::spelling_help{}};
    return c_.report(user,
                     src,
                     sema::error::UNDECLARED_IDENTIFIER,
                     fmt::format("Module '{}' has no member named '{}'", m.name, name),
                     help.note,
                     std::move(help.fixes));
}

auto modules::analyze_import(inst_id inst) -> result<operand> {
    const auto  import{import_id{a_.mod().data_of(inst).un.aux}};
    const auto& info{a_.mod().import_at(import)};
    return comp::modules{a_.comp_}.import_target(a_.u_, import, info.spec);
}

auto modules::module_member(const module_ref& m, std::string_view name, const source& src)
    -> result<operand> {
    const auto value{TRY(comp::modules{a_.comp_}.module_member(m, name, a_.u_, src))};
    if (const auto decl{module_decl(m, name)}) {
        attributes{a_}.warn_deprecated_decl(*m.target, *decl, src);
        lsp_index{a_}.note_member_decl(src, *m.target, *decl);
    }
    return value;
}

auto modules::module_decl(const module_ref& m, std::string_view name) const
    -> stdx::option<decl_id> {
    const auto& uir{*m.target->uir};
    for (const auto decl : uir.root_namespace().decls) {
        if (uir.string(uir.decl_at(decl).name) == name) { return decl; }
    }

    return stdx::none;
}

} // namespace ghoti::sema::analysis
