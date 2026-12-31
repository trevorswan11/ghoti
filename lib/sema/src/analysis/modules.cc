#include "modules.hh"

#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "ast/statement.hh"
#include "attributes.hh"
#include "decls.hh"
#include "index.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::analysis {

auto comp::modules::import_target(const unit& u, import_id import, std::string_view name)
    -> result<operand> {
    const auto& info{u.uir->import_at(import)};
    // An import that didn't load was reported by the loader
    if (!info.path) { return stdx::err{stop::POISON}; }
    for (const auto& target : c_.units()) {
        if (target.source->path != *info.path) { continue; }
        // A module only taken apart was given no name, so it goes by what it was imported as
        const bool unnamed{u.source->ast.get_as<ast::import_stmt>(info.node).taken.has_value()};
        return module_ref{&target, unnamed ? std::string_view{info.spec} : name};
    }

    // The program lowers every module its imports load
    UNREACHABLE("an import's module is one of the program's units");
}

auto comp::modules::captured(ip::index held) const -> stdx::option<module_ref> {
    if (!c_.constants().is_type(held)) { return stdx::none; }
    const auto named{c_.constants().type_at(held).get_data().as_opt<types::module_t>()};
    if (!named) { return stdx::none; }
    const auto& path{named->imported.path};
    for (const auto& target : c_.units()) {
        if (target.source->path == path) {
            return module_ref{&target, c_.lasting_name(path.filename().string())};
        }
    }
    return stdx::none;
}

auto comp::modules::prelude_module() -> stdx::option<module_ref> {
    if (!c_.prelude_unit_) { return stdx::none; }
    return module_ref{c_.units_[*c_.prelude_unit_], "builtin"};
}

auto comp::modules::out_of_reach_of(const mod::module_t&       from,
                                    const mod::module_t&       owner,
                                    ast::access_level          level,
                                    stdx::option<ast::node_id> declared,
                                    std::string_view           name,
                                    const std::string&         what) const -> out_of_reach {
    const auto&  modules{c_.ctx_.modules};
    out_of_reach out;
    if (level == ast::access_level::MODULE) {
        const auto folder{modules.module_folder(owner.path)};
        out.message = fmt::format("{} is only usable in the module '{}'",
                                  what,
                                  folder ? folder->filename().string() : std::string{});
    } else if (level == ast::access_level::PACKAGE) {
        out.message = fmt::format("{} is only usable in its own package", what);
    } else {
        out.message = fmt::format("{} is private to its file", what);
    }

    // The declaration is in another file, which is where the narrowest level that reaches goes
    using enum ast::access_level;
    const auto wanted{modules.module_folder(owner.path) && modules.reaches(MODULE, owner, from)
                          ? MODULE
                      : modules.reaches(PACKAGE, owner, from) ? PACKAGE
                                                              : EVERYWHERE};
    if (!declared) { return out; }
    if (auto fix{sema::public_fix(owner, *declared, name, wanted)}) {
        out.fixes.emplace_back(std::move(*fix));
    }
    return out;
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
        if (!c_.ctx_.modules.reaches(d.access(), *target.source, *user.source)) {
            const auto written{d.node ? target.source->ast.get_as_opt<ast::decl_stmt>(*d.node)
                                      : stdx::none};
            auto       hidden{out_of_reach_of(
                *user.source,
                *target.source,
                d.access(),
                written ? stdx::option<ast::node_id>{ast::node_id{written->name}} : stdx::none,
                name,
                fmt::format("Symbol '{}' of module '{}'", name, m.name))};
            return c_.report(user,
                             src,
                             sema::error::ILLEGAL_PRIVATE_ACCESS,
                             std::move(hidden.message),
                             stdx::none,
                             std::move(hidden.fixes));
        }

        // A use from another module is located at the declaration it reaches
        return comp::decls{c_}.analyze_decl(
            target, decl, target.index == user.index ? src : source{*d.node});
    }

    // The declarations `user` could have named instead
    std::vector<std::string_view> candidates;
    for (const auto decl : uir.root_namespace().decls) {
        const auto& d{uir.decl_at(decl)};
        if (c_.ctx_.modules.reaches(d.access(), *target.source, *user.source)) {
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
    auto value{TRY(comp::modules{a_.comp_}.module_member(m, name, a_.u_, src))};
    if (const auto decl{module_decl(m, name)}) {
        attributes{a_}.warn_deprecated_decl(*m.target, *decl, src);
        lsp_index{a_}.note_member_decl(src, *m.target, *decl);
    }
    return value;
}

auto modules::module_decl(const module_ref& m, std::string_view name) -> stdx::option<decl_id> {
    const auto& uir{*m.target->uir};
    for (const auto decl : uir.root_namespace().decls) {
        if (uir.string(uir.decl_at(decl).name) == name) { return decl; }
    }

    return stdx::none;
}

} // namespace ghoti::sema::analysis
