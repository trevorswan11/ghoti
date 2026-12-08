#include "driver/cmd/lsp/session.hh"

#include <array>
#include <atomic>
#include <filesystem>
#include <ostream>
#include <utility>
#include <vector>

#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "compiler/module/error.hh"
#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/parse_cache.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/sema.hh"

namespace ghoti::lsp {

analysis_session::analysis_session(mod::overlay_loader&            loader,
                                   std::ostream&                   error_stream,
                                   stdx::option<mod::parse_cache&> cache) noexcept
    : manager_{loader}, ctx_{manager_, error_stream, false} {
    PROFILE_FUNCTION();
    if (cache) { manager_.set_parse_cache(*cache); }
    // The editor checks test blocks too
    ctx_.testing = true;
    if (const auto checked{mod::check_overrides()}; !checked) {
        fmt::println(error_stream, "{}", checked.error());
        return;
    }

    const auto stdlib_path{mod::find_stdlib()};
    if (!stdlib_path) {
        fmt::println(error_stream, "could not locate the ghoti standard library");
        return;
    }

    if (auto res{manager_.add_library_module("std", *stdlib_path)}; !res) {
        fmt::println(error_stream, "failed to register stdlib: {}", res.error());
    }
}

analysis_session::analysis_session(mod::overlay_loader&            loader,
                                   std::ostream&                   error_stream,
                                   stdx::option<mod::parse_cache&> cache,
                                   analysis_session&               parent) noexcept
    : parent_{parent}, manager_{loader, parent.manager_},
      ctx_{manager_, error_stream, false, parent.ctx_} {
    ASSERT(parent.is_frozen(), "a session is only built over a frozen one");
    if (cache) { manager_.set_parse_cache(*cache); }
}

auto analysis_session::analyze(const std::filesystem::path&           entry_path,
                               stdx::option<const std::atomic<bool>&> cancel)
    -> stdx::result<gsl::not_null<mod::module_t*>, mod::diagnostic> {
    PROFILE_FUNCTION();
    // A poisoned/errored module is still returned so its diagnostics can be reported
    const auto root{TRY(manager_.try_get_file_module(entry_path))};
    // The editor analyzes whatever parsed, its syntax errors kept in `parse_diagnostics`
    // A parent's module was analyzed in full by the session that holds it
    if (!manager_.owns(*root)) { return root; }
    if (root->is_errored()) { root->state = mod::module_state::PARSED; }
    // Another root reached this one and analyzed all of it, its tests included
    if (checked_.contains(root.get())) { return root; }
    const std::array roots{root};
    run_sema(roots, cancel);
    return root;
}

auto analysis_session::analyze_all(gsl::span<const std::filesystem::path> entry_paths,
                                   stdx::option<const std::atomic<bool>&> cancel)
    -> std::vector<std::pair<std::filesystem::path, mod::diagnostic>> {
    PROFILE_FUNCTION();
    std::vector<std::pair<std::filesystem::path, mod::diagnostic>> failed;
    std::vector<gsl::not_null<mod::module_t*>>                     roots;
    for (const auto& path : entry_paths) {
        if (cancel && cancel->load(std::memory_order_relaxed)) { return failed; }
        auto root{manager_.try_get_file_module(path)};
        if (!root) {
            failed.emplace_back(path, std::move(root.error()));
            continue;
        }
        // A parent's module was analyzed in full by the session that holds it
        if (!manager_.owns(**root)) { continue; }
        if ((*root)->is_errored()) { (*root)->state = mod::module_state::PARSED; }
        if (!checked_.contains(root->get())) { roots.emplace_back(*root); }
    }

    if (!roots.empty()) { run_sema(roots, cancel); }
    return failed;
}

auto analysis_session::run_sema(module_roots roots, stdx::option<const std::atomic<bool>&> cancel)
    -> void {
    PROFILE_FUNCTION();
    auto lowered{lower(roots, cancel)};
    if (cancel && cancel->load(std::memory_order_relaxed)) { return; }
    DISCARD(check(std::move(lowered), roots, cancel, false));
}

auto analysis_session::lower(module_roots roots, stdx::option<const std::atomic<bool>&> cancel)
    -> std::vector<sema::astgen::lowered_module> {
    PROFILE_FUNCTION();
    const auto cfg{sema::cfg_context::from(ctx_)};
    auto       lowered{sema::astgen::lower_reachable(
        roots, {.cfg = cfg, .modules = manager_, .lenient = true, .cancel = cancel})};

    // AstGen's errors are the module's own, and Sema still runs so the rest keeps its types
    for (auto& item : lowered) {
        if (item.result.diagnostics.empty()) { continue; }
        item.source->absorb_sema_diagnostics(std::move(item.result.diagnostics));
    }
    return lowered;
}

auto analysis_session::freeze(std::vector<sema::astgen::lowered_module> lowered,
                              module_roots                              roots,
                              stdx::option<const std::atomic<bool>&>    cancel) -> bool {
    PROFILE_FUNCTION();
    if (!check(std::move(lowered), roots, cancel, true)) { return false; }
    layer_->freeze();
    return true;
}

auto analysis_session::digest() const -> u64 {
    ASSERT(layer_, "only a session that kept its analysis has a digest");
    return layer_->digest();
}

auto analysis_session::check(std::vector<sema::astgen::lowered_module> lowered,
                             module_roots                              roots,
                             stdx::option<const std::atomic<bool>&>    cancel,
                             bool                                      keep) -> bool {
    PROFILE_FUNCTION();
    const std::vector<gsl::not_null<const mod::module_t*>> programs{roots.begin(), roots.end()};
    sema::analyze_options                                  opts{
        .check_all = true, .index = true, .test_all = true, .cancel = cancel};
    if (!parent_ && !keep) {
        opts.checked_before = checked_;
        auto out{sema::analyze(
            ctx_, {.root = roots.front(), .modules = lowered, .roots = programs}, opts)};
        // A cancelled analysis is thrown away, so nothing of it is indexed or kept
        if (out.cancelled) { return false; }
        record(out, lowered, roots);
        return true;
    }

    const auto under{parent_.and_then(
        [](analysis_session& p) -> stdx::option<const sema::layer&> { return *p.layer_; })};
    auto       analyzed{stdx::make_nullable_box<sema::layer>(
        ctx_, sema::layer_input{.modules = std::move(lowered), .roots = programs}, opts, under)};
    if (analyzed->result().cancelled) { return false; }
    record(analyzed->result(), analyzed->modules(), roots);
    if (keep) { layer_ = std::move(analyzed); }
    return true;
}

auto analysis_session::record(sema::outcome&                          out,
                              gsl::span<sema::astgen::lowered_module> lowered,
                              module_roots                            roots) -> void {
    // Names are indexed once Sema typed what they declare, so each use reads that type
    for (auto& item : lowered) {
        sema::astgen::index_names(item);
        checked_.insert(item.source.get());
    }

    // A parent's module is sealed, so what this analysis found in it is kept beside it
    const auto shown_by{[&](const auto& d) -> stdx::option<mod::module_t&> {
        return d.origin().and_then(
            [&](const mod::module_t& m) { return manager_.find_file_module(m.path); });
    }};
    for (auto& w : out.warnings) {
        const auto owner{shown_by(w)};
        if (owner && !manager_.owns(*owner)) {
            parent_reports_[owner->path].warnings.emplace_back(std::move(w));
            continue;
        }
        owner.value_or(*roots.front()).warnings.emplace_back(std::move(w));
    }
    for (auto& d : out.diagnostics) {
        const auto owner{shown_by(d)};
        if (owner && !manager_.owns(*owner)) {
            parent_reports_[owner->path].errors.push_back(d);
            continue;
        }
        sema::diagnostics single{};
        single.push_back(d);
        owner.value_or(*roots.front()).absorb_sema_diagnostics(std::move(single));
    }
    for (auto& [path, reports] : parent_reports_) { reports.errors.remove_duplicates(); }
}

} // namespace ghoti::lsp
