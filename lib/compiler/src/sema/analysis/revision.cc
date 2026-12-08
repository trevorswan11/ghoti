#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/fingerprint.hh"
#include "compiler/module/module.hh"
#include "compiler/module/text_shift.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/uir/uir.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::analysis {

namespace {

// Each of a module's declarations written outside the changed bodies, in the order AstGen made them
[[nodiscard]] auto declared_outside(const unit& u, const mod::text_shift& shift, bool old)
    -> std::vector<decl_id> {
    std::vector<decl_id> outside;
    const auto           decls{u.uir->decls()};
    for (usize i{0}; i < decls.size(); ++i) {
        const auto& d{decls[i]};
        if (d.node) {
            const auto at{u.source->source.offset_of(u.source->ast.location_of(*d.node))};
            if (old ? shift.in_old_body(at) : shift.in_new_body(at)) { continue; }
        }
        outside.emplace_back(decl_id{static_cast<u32>(i)});
    }
    return outside;
}

// The `func` a declaration's value is, when it is nothing more
[[nodiscard]] auto function_of(const module_t& m, const decl& d) -> stdx::option<inst_id> {
    const auto body{m.body(d.value_body)};
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return stdx::none; }
    const auto yielded{as_inst(m.data_of(body.back()).un.operand)};
    if (!yielded || m.tag_of(*yielded) != tag::func) { return stdx::none; }
    return *yielded;
}

} // namespace

auto compilation::add_revision(const body_revision& revised) -> bool {
    const auto unit_of{[&](const mod::module_t& m) -> stdx::option<const unit&> {
        for (const auto& u : units()) {
            if (u.source.get() == &m) { return u; }
        }
        return stdx::none;
    }};
    const auto before{unit_of(*revised.before)};
    const auto after{unit_of(*revised.after)};
    if (!before || !after || owns(*before) || !owns(*after)) { return false; }

    revision rev{
        .before  = &*before,
        .after   = &*after,
        .spec    = &revised,
        .shift   = revised.shift(),
        .home    = std::vector<stdx::option<decl_id>>(after->uir->decls().size()),
        .current = std::vector<stdx::option<decl_id>>(before->uir->decls().size()),
    };

    // Outside the changed bodies the two texts are one, so AstGen made the same declarations
    const auto old_decls{declared_outside(*before, rev.shift, true)};
    const auto new_decls{declared_outside(*after, rev.shift, false)};
    if (old_decls.size() != new_decls.size()) { return false; }
    for (usize i{0}; i < old_decls.size(); ++i) {
        const auto& was{before->uir->decl_at(old_decls[i])};
        const auto& is{after->uir->decl_at(new_decls[i])};
        if (was.kind != is.kind || before->uir->string(was.name) != after->uir->string(is.name)) {
            return false;
        }
        rev.home[std::to_underlying(new_decls[i])].emplace(old_decls[i]);
        rev.current[std::to_underlying(old_decls[i])].emplace(new_decls[i]);
    }

    revision_of_.emplace(before->index, revisions_.size());
    revision_of_.emplace(after->index, revisions_.size());
    revisions_.emplace_back(std::move(rev));
    return true;
}

auto compilation::home_of(const unit& u, decl_id decl) const -> placed_decl {
    const auto rev{revision_of(u)};
    if (!rev || rev->after.get() != &u) { return {&u, decl}; }
    const auto home{rev->home[std::to_underlying(decl)]};
    return home ? placed_decl{rev->before, *home} : placed_decl{&u, decl};
}

auto compilation::current_of(const unit& u, decl_id decl) const -> placed_decl {
    const auto rev{revision_of(u)};
    if (!rev || rev->before.get() != &u) { return {&u, decl}; }
    const auto current{rev->current[std::to_underlying(decl)]};
    return current ? placed_decl{rev->after, *current} : placed_decl{&u, decl};
}

auto compilation::current_span(const mod::module_t& m, source_span span) const -> source_span {
    for (const auto& rev : revisions_) {
        if (rev.before->source.get() != &m) { continue; }
        return rev.shift.to_after(span).value_or(span);
    }
    return span;
}

auto compilation::analyze_revision(const revision& rev) -> void {
    PROFILE_FUNCTION();
    const auto& now{*rev.after->uir};
    const auto  decls{now.decls()};
    for (const auto& body : rev.spec->bodies) {
        const auto written{std::ranges::find_if(decls, [&](const decl& d) {
            return d.node && d.node->get_index() == body.owner.get_index();
        })};
        if (written == decls.end()) {
            // A test is lowered only for a test build
            if (rev.after->source->ast.get_as_opt<ast::test_stmt>(body.owner)) { continue; }
            misfit_ = true;
            return;
        }
        const decl_id decl{static_cast<u32>(written - decls.begin())};
        const auto    home{rev.home[std::to_underlying(decl)]};
        if (!home) {
            misfit_ = true;
            return;
        }

        // The parent made a function of the body for each analysis it ran of it
        std::vector<gsl::not_null<instance*>> made;
        for (const auto fn : instances_) {
            if (fn->owner == rev.before && fn->decl == *home) { made.emplace_back(fn); }
        }
        for (const auto old : made) {
            if (old->is_test) {
                analyze_test(*rev.after, decl);
                continue;
            }

            const auto func{function_of(now, *written)};
            if (!func || !old->bindings.empty() || old->env) {
                misfit_ = true;
                return;
            }
            // The same function as the parent's, read from the new text
            auto& fn{*instances_.emplace_back(arena_.make<instance>(*old))};
            fn.owner    = rev.after;
            fn.decl     = decl;
            fn.func     = *func;
            fn.queued   = true;
            fn.analyzed = false;
            fn.sealed   = false;
            fn.made_at.reset();
            DISCARD(analyze_body(fn));
        }
        if (cancelled()) { return; }
    }
}

} // namespace ghoti::sema::analysis

namespace ghoti::sema {

auto revised_bodies(const mod::module_t&          before,
                    const mod::lexed_tokens&      before_tokens,
                    const mod::module_t&          after,
                    const mod::comptime_read_set& read) -> stdx::option<body_revision> {
    auto changes{mod::changed_bodies(
        before.source, before.ast, before_tokens, after.source, after.ast, read)};
    if (!changes) { return stdx::none; }
    return body_revision{.before = &before,
                         .after  = &after,
                         .bodies = std::move(changes->bodies),
                         .kept   = std::move(changes->kept)};
}

} // namespace ghoti::sema
