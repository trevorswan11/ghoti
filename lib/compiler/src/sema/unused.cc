#include "compiler/sema/unused.hh"

#include <algorithm>
#include <array>
#include <deque>
#include <filesystem>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/suppressions.hh"
#include "compiler/syntax/lexer.hh"
#include "compiler/syntax/token_type.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

namespace {

// Where each identifier is spelled, a member after a `.` left out
class spellings {
  public:
    explicit spellings(std::string_view source) {
        syntax::lexer lexer{source};
        auto          previous{syntax::token_type_t::END};
        for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
             previous = token.type, token = lexer.advance()) {
            if (token.type == syntax::token_type_t::IDENT &&
                previous != syntax::token_type_t::DOT) {
                // `@"name"` uses the name it spells
                const std::string_view name{
                    token.is_raw_identifier()
                        ? std::string_view{owned_.emplace_back(token.materialize_raw_identifier())}
                        : token.slice};
                at_[name].emplace_back<source_location>({token.line, token.column});
            }
        }
    }

    // Whether `name` is spelled in `[from, to)` anywhere but at `declared`
    [[nodiscard]] auto used(std::string_view name,
                            source_location  declared,
                            source_location  from,
                            source_location  to) const -> bool {
        const auto found{at_.find(name)};
        if (found == at_.end()) { return false; }
        // Lexed in order, so a name's spellings are sorted
        const auto& spots{found->second};
        for (auto at{std::ranges::lower_bound(spots, from)}; at != spots.end() && *at < to; ++at) {
            if (*at != declared) { return true; }
        }
        return false;
    }

  private:
    ankerl::unordered_dense::map<std::string_view, std::vector<source_location>> at_;
    std::deque<std::string>                                                      owned_;
};

[[nodiscard]] auto exempt(std::string_view name) -> bool {
    return name.empty() || name.starts_with('_');
}

// Builds the list for one module
class finder {
  public:
    explicit finder(const mod::module_t& m) : tree_{m.ast}, spelled_{std::string_view{m.source}} {
        collect_members();
    }

    auto run() -> std::vector<unused_name> {
        for (const auto root : tree_) { top_level(root); }
        functions();
        return std::move(out_);
    }

  private:
    [[nodiscard]] auto span_of(ast::node_id id) const -> source_span {
        return {tree_.location_of(id), tree_.end_location_of(id)};
    }

    // A type's or an impl's member declarations, which aren't locals however deep they sit
    auto collect_members() -> void {
        const auto add{[&](const auto& list) {
            for (const auto member : list) { members_.insert(ast::node_id{member}.get_index()); }
        }};
        const auto add_groups{[&](const auto& groups) {
            for (const auto& group : groups) {
                for (const auto& arm : group.arms) { add(arm.items); }
            }
        }};
        for (const auto id : tree_.nodes_of<ast::struct_expr>()) {
            const auto& st{tree_.get_as<ast::struct_expr>(id)};
            add(st.members);
            add_groups(st.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::union_expr>()) {
            const auto& un{tree_.get_as<ast::union_expr>(id)};
            add(un.members);
            add_groups(un.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::enum_expr>()) {
            const auto& en{tree_.get_as<ast::enum_expr>(id)};
            add(en.members);
            add_groups(en.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::impl_stmt>()) {
            add(tree_.get_as<ast::impl_stmt>(id).members);
        }
    }

    auto report(std::string_view name, unused_kind kind, source_span named, source_span statement)
        -> void {
        out_.emplace_back<unused_name>(
            {.name = name, .kind = kind, .named = named, .statement = statement});
    }

    // A private top-level declaration or an import nothing else in the file names
    auto top_level(ast::node_id id) -> void {
        if (const auto cfg{tree_.get_as_opt<ast::cfg_stmt>(id)}) {
            for (const auto& arm : cfg->arms) {
                for (const auto item : arm.items) { top_level(ast::node_id{item}); }
            }
            return;
        }
        if (const auto import_node{tree_.get_as_opt<ast::import_stmt>(id)}) {
            const auto named{import_node->get_name(tree_)};
            if (!named || exempt(named->second) || ast::import_stmt::is_public(id)) { return; }

            // Loading std alone brings its panic handlers and test runner
            const auto library{tree_.get_as_opt<ast::identifier_expr>(import_node->payload)};
            if (library && library->name == "std") { return; }

            const auto at{span_of(ast::node_id{named->first})};
            if (!spelled_.used(named->second, at.start, {0, 0}, file_end_)) {
                report(named->second, unused_kind::IMPORT, at, span_of(id));
                out_.back().aliased = import_node->alias.has_value();
            }
            return;
        }

        const auto decl{tree_.get_as_opt<ast::decl_stmt>(id)};
        if (!decl || decl->is_synthesized || decl->destructure) { return; }
        using enum ast::decl_modifiers;
        if (decl->has_modifier(PUBLIC) || decl->has_modifier(EXTERN) ||
            decl->has_modifier(EXPORT) || decl->has_modifier(WEAK)) {
            return;
        }
        const auto name{tree_.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name || exempt(name->name)) { return; }
        const auto at{span_of(ast::node_id{decl->name})};
        if (!spelled_.used(name->name, at.start, {0, 0}, file_end_)) {
            report(name->name, unused_kind::DECLARATION, at, span_of(id));
        }
    }

    // Each function's parameters and locals, and each test's locals
    auto functions() -> void {
        std::vector<source_span> bodies;
        for (const auto id : tree_.nodes_of<ast::function_expr>()) {
            const auto& fn{tree_.get_as<ast::function_expr>(id)};
            if (!fn.body) { continue; }
            bodies.emplace_back(span_of(ast::node_id{*fn.body}));
            // A parameter is in scope over later parameters, the return type and the body
            const auto inside{span_of(id)};
            for (const auto& param : fn.parameters) {
                const auto name{tree_.get_as_opt<ast::identifier_expr>(ast::node_id{param.name})};
                if (!name || exempt(name->name)) { continue; }
                const auto at{span_of(ast::node_id{param.name})};
                if (!spelled_.used(name->name, at.start, inside.start, inside.end)) {
                    report(name->name, unused_kind::PARAMETER, at, {});
                }
            }
        }
        for (const auto id : tree_.nodes_of<ast::test_stmt>()) {
            bodies.emplace_back(span_of(ast::node_id{tree_.get_as<ast::test_stmt>(id).block}));
        }

        // A local is in scope from its declaration to the end of the body around it
        struct local {
            ast::node_id              id;
            source_span               statement;
            stdx::option<source_span> around{};
        };
        std::vector<local> locals;
        for (const auto id : tree_.nodes_of<ast::decl_stmt>()) {
            if (members_.contains(id.get_index())) { continue; }
            const auto& decl{tree_.get_as<ast::decl_stmt>(id)};
            if (decl.is_synthesized || decl.destructure) { continue; }
            locals.emplace_back<local>({.id = id, .statement = span_of(id)});
        }
        innermost_bodies(bodies, locals);

        for (const auto& [id, statement, around] : locals) {
            if (!around) { continue; }
            const auto& decl{tree_.get_as<ast::decl_stmt>(id)};
            const auto  name{tree_.get_as_opt<ast::identifier_expr>(decl.name)};
            if (!name || exempt(name->name)) { continue; }
            const auto at{span_of(ast::node_id{decl.name})};
            if (!spelled_.used(name->name, at.start, at.start, around->end)) {
                report(name->name, unused_kind::LOCAL, at, statement);
            }
        }
    }

    // Sets each local's innermost body holding its statement
    static auto innermost_bodies(std::vector<source_span> bodies, auto& locals) -> void {
        // Bodies nest or don't meet, so one walk in source order keeps the open ones on a stack
        std::ranges::sort(bodies, [](const source_span& a, const source_span& b) {
            return a.start != b.start ? a.start < b.start : b.end < a.end;
        });
        std::vector<usize> order(locals.size());
        for (usize i{0}; i < order.size(); ++i) { order[i] = i; }
        std::ranges::sort(order, [&](usize a, usize b) {
            return locals[a].statement.start < locals[b].statement.start;
        });

        std::vector<source_span> open;
        usize                    next{0};
        for (const auto i : order) {
            auto& at{locals[i]};
            for (; next < bodies.size() && bodies[next].start <= at.statement.start; ++next) {
                while (!open.empty() && open.back().end <= bodies[next].start) { open.pop_back(); }
                open.push_back(bodies[next]);
            }
            while (!open.empty() && open.back().end <= at.statement.start) { open.pop_back(); }
            for (const auto& held : open | std::views::reverse) {
                if (at.statement.end <= held.end) {
                    at.around = held;
                    break;
                }
            }
        }
    }

  private:
    const ast::AST& tree_;
    spellings       spelled_;
    // Past every position in the file
    source_location                     file_end_{std::numeric_limits<usize>::max(), 0};
    ankerl::unordered_dense::set<usize> members_;
    std::vector<unused_name>            out_;
};

} // namespace

auto unused_names(const mod::module_t& m) -> std::vector<unused_name> {
    PROFILE_FUNCTION();
    return finder{m}.run();
}

auto unused_reports(const mod::module_t& m, gsl::span<const std::string_view> kept)
    -> std::vector<unused_report> {
    // A file with syntax errors has names cut off from their uses, so it waits until it parses
    if (m.is_start || !m.parse_diagnostics.empty()) { return {}; }

    std::vector<unused_report> reports;
    const auto                 nolint{suppressions::of(std::string_view{m.source})};
    for (const auto& found : unused_names(m)) {
        if (found.kind == unused_kind::DECLARATION &&
            std::ranges::find(kept, found.name) != kept.end()) {
            continue;
        }
        if (nolint.suppresses(found.named.start.line, error::UNUSED_DECLARATION)) { continue; }
        const auto what{[&] {
            switch (found.kind) {
            case unused_kind::LOCAL:       return "Local";
            case unused_kind::PARAMETER:   return "Parameter";
            case unused_kind::DECLARATION: return "Declaration";
            case unused_kind::IMPORT:      return "Import";
            }
            return "Name";
        }()};
        diagnostic d{fmt::format("{} '{}' is never used", what, found.name),
                     error::UNUSED_DECLARATION,
                     found.named};
        d.set_origin(m);
        if (found.statement != source_span{}) {
            d.with_fix(fmt::format("Remove '{}'", found.name),
                       {{.span = found.statement, .replacement = ""}});
        }
        if (found.kind == unused_kind::IMPORT) {
            d.with_fix("Discard it with 'as _'",
                       {{.span        = found.named,
                         .replacement = found.aliased ? "_" : fmt::format("{} as _", found.name)}});
        } else {
            d.with_fix(fmt::format("Rename it '_{}'", found.name),
                       {{.span = found.named, .replacement = fmt::format("_{}", found.name)}});
        }
        reports.emplace_back<unused_report>({std::move(d), found.named});
    }
    return reports;
}

auto in_library(const mod::module_manager& modules, const std::filesystem::path& path) -> bool {
    constexpr std::array<std::string_view, 3> libraries{"std", "core", "compiler_rt"};
    return std::ranges::any_of(libraries, [&](std::string_view name) {
        const auto root{modules.find_loaded_library_module(name)};
        if (!root) { return false; }
        const auto folder{root->path.parent_path()};
        return std::ranges::mismatch(folder, path).in1 == folder.end();
    });
}

} // namespace ghoti::sema
