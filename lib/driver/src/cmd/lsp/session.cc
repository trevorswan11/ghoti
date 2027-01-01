#include "driver/cmd/lsp/session.hh"

#include <array>
#include <atomic>
#include <filesystem>
#include <ostream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fmt/base.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/build/options.hh"
#include "driver/cmd/c_headers.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/carried.hh"
#include "module/error.hh"
#include "module/fingerprint.hh"
#include "module/module.hh"
#include "module/overlay_loader.hh"
#include "module/parse_cache.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "sema/astgen/astgen.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/context.hh"
#include "sema/sema.hh"
#include "sema/unread_names.hh"
#include "sema/unused.hh"
#include "sema/warnings.hh"
#include "support/diagnostic.hh"
#include "support/env.hh"
#include "support/path_utils.hh"

namespace ghoti::lsp {

analysis_session::analysis_session(mod::overlay_loader&            loader,
                                   std::ostream&                   error_stream,
                                   stdx::option<mod::parse_cache&> cache,
                                   const analysis_config&          config) noexcept
    : manager_{loader}, ctx_{manager_, error_stream, false, config.target_options()},
      library_tests_{config.library_tests} {
    PROFILE_FUNCTION();
    manager_.enable_syntax_recovery();
    if (cache) { manager_.set_parse_cache(*cache); }
    // The editor checks test blocks too
    ctx_.testing         = true;
    ctx_.link_libc       = config.links_c_library();
    ctx_.build_mode      = config.mode;
    ctx_.runtime_safety  = cmd::build::mode_has_runtime_safety(config.mode);
    ctx_.warnings        = config.warnings;
    ctx_.eval_step_limit = config.comptime_step_limit;
    ctx_.eval_heap_limit = config.comptime_heap_limit;
    ctx_.comptime_seed   = config.comptime_seed.value_or(sema::DEFAULT_COMPTIME_SEED);

    // Translations go in the workspace's cache, or the user's where no workspace says which
    std::error_code ec;
    const auto      shared{
        user_cache_dir().transform([](const std::filesystem::path& dir) { return dir / "local"; })};
    c_headers_ = stdx::make_nullable_box<cmd::c_header_translator>(
        config.c_headers,
        config.target.value_or(std::string{}),
        config.cache_dir ? *config.cache_dir
        : shared         ? *shared
                         : std::filesystem::temp_directory_path(ec) / "ghoti-cache");
    manager_.set_c_headers(*c_headers_);
    manager_.set_packages(config.packages);
    if (const auto checked{mod::check_overrides()}; !checked) {
        fmt::println(error_stream, "{}", checked.error());
        return;
    }

    const auto stdlib_path{config.std_path ? config.std_path : mod::find_stdlib()};
    if (!stdlib_path) {
        fmt::println(error_stream, "could not locate the ghoti standard library");
    } else if (auto res{manager_.add_library_module("std", *stdlib_path)}; !res) {
        fmt::println(error_stream, "failed to register stdlib: {}", res.error());
    }
    for (const auto& module : config.modules) {
        if (auto res{manager_.add_library_module(module.name, module.path)}; !res) {
            fmt::println(
                error_stream, "failed to register module '{}': {}", module.name, res.error());
        }
    }
}

analysis_session::analysis_session(mod::overlay_loader&            loader,
                                   std::ostream&                   error_stream,
                                   stdx::option<mod::parse_cache&> cache,
                                   analysis_session&               parent) noexcept
    : parent_{parent}, manager_{loader, parent.manager_},
      ctx_{manager_, error_stream, false, parent.ctx_}, library_tests_{parent.library_tests_} {
    ASSERT(parent.is_frozen(), "a session is only built over a frozen one");
    manager_.enable_syntax_recovery();
    if (cache) { manager_.set_parse_cache(*cache); }
}

auto analysis_session::analyze(const std::filesystem::path&           entry_path,
                               stdx::option<const std::atomic<bool>&> cancel)
    -> stdx::result<gsl::not_null<mod::module_t*>, mod::diagnostic> {
    PROFILE_FUNCTION();
    // A poisoned/errored module is still returned so its diagnostics can be reported
    const auto root{TRY(manager_.try_get_file_module(entry_path))};
    // A parent's module was analyzed in full by the session that holds it
    if (!manager_.owns(*root)) { return root; }
    // The editor analyzes whatever parsed, its syntax errors kept in `parse_diagnostics`
    if (root->is_errored()) { root->state = mod::module_state::PARSED; }
    // One whose tests were left out is analyzed again when it is asked for itself
    if (untested_.erase(root.get()) != 0) { checked_.erase(root.get()); }
    // Another root reached this one and analyzed all of it, its tests included
    if (checked_.contains(root.get())) { return root; }
    const std::array roots{root};
    run_sema(roots, cancel, false);
    return root;
}

auto analysis_session::analyze_all(gsl::span<const std::filesystem::path> entry_paths,
                                   stdx::option<const std::atomic<bool>&> cancel,
                                   bool                                   keep)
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
        if (!manager_.owns(**root)) {
            report_left_unused(**root);
            continue;
        }
        if ((*root)->is_errored()) { (*root)->state = mod::module_state::PARSED; }
        if (!checked_.contains(root->get())) { roots.emplace_back(*root); }
    }

    if (!roots.empty()) { run_sema(roots, cancel, keep); }
    return failed;
}

auto analysis_session::report_left_unused(const mod::module_t& library) -> void {
    const bool left{parent_ && parent_->ctx_.defers_library_unused};
    if (!left || !sema::in_library(manager_, library.path) ||
        !unused_reported_.insert(&library).second) {
        return;
    }

    auto& reports{parent_reports_[library.path]};
    for (auto& [d, named] : sema::unused_reports(library, {})) {
        const auto level{ctx_.warnings.of(d.get_error())};
        if (level == sema::warning_level::ALLOW) { continue; }
        if (level == sema::warning_level::DENY) {
            reports.errors.push_back(d);
            continue;
        }
        d.set_level(diagnostic_level::WARNING);
        reports.warnings.emplace_back(std::move(d));
    }
}

auto analysis_session::run_sema(module_roots                           roots,
                                stdx::option<const std::atomic<bool>&> cancel,
                                bool                                   keep) -> void {
    PROFILE_FUNCTION();
    auto lowered{lower(roots, cancel)};
    if (cancel && cancel->load(std::memory_order_relaxed)) { return; }
    if (!keep) {
        DISCARD(check(std::move(lowered), roots, cancel, false));
        return;
    }
    DISCARD(freeze(std::move(lowered), roots, cancel));
}

auto analysis_session::in_library(const mod::module_t& module) const -> bool {
    const auto library{manager_.find_loaded_library_module("std")};
    return library && path_utils::is_within(module.path, library->path.parent_path());
}

auto analysis_session::wants_library_tests(module_roots roots) const -> bool {
    return library_tests_ &&
           std::ranges::any_of(roots, [&](const auto root) { return in_library(*root); });
}

auto analysis_session::tokens_of(const mod::module_t& module) -> const mod::lexed_tokens& {
    auto& tokens{lexed_[&module]};
    if (!tokens) { tokens = stdx::make_nullable_box<mod::lexed_tokens>(mod::lex_tokens(module)); }
    return *tokens;
}

auto analysis_session::revise(gsl::span<const std::filesystem::path> changed,
                              stdx::option<const std::atomic<bool>&> cancel) -> revised {
    PROFILE_FUNCTION();
    ASSERT(parent_ && parent_->layer_, "only a session over a kept analysis revises it");
    const auto& under{*parent_->layer_};
    const auto& read{under.comptime_read()};

    std::vector<gsl::not_null<mod::module_t*>> roots;
    std::vector<sema::body_revision>           revisions;
    for (const auto& path : changed) {
        const auto before{std::as_const(parent_->manager_).find_loaded(path)};
        if (!before || !parent_->manager_.owns(*before)) { return revised::MISFIT; }
        const auto after{manager_.try_revise_file_module(path)};
        if (!after) { return revised::MISFIT; }
        // A syntax error inside a body leaves a recovered tree to revise, as `analyze` checks one
        if ((*after)->is_errored()) { (*after)->state = mod::module_state::PARSED; }

        const auto ran{read.find(&*before)};
        auto       bodies{
            sema::revised_bodies(*before,
                                 parent_->tokens_of(*before),
                                 **after,
                                 ran != read.end() ? ran->second : mod::comptime_read_set{})};
        if (!bodies) { return revised::MISFIT; }
        roots.emplace_back(*after);
        revisions.emplace_back(std::move(*bodies));
    }

    auto lowered{lower(roots, cancel)};
    if (cancel && cancel->load(std::memory_order_relaxed)) { return revised::CANCELLED; }
    // A body can't bring in a module the parent never read
    if (lowered.size() != roots.size()) { return revised::MISFIT; }

    for (const auto& revision : revisions) {
        manager_.note_shift(revision.after->path, revision.shift());
    }

    const std::vector<gsl::not_null<const mod::module_t*>> programs{roots.begin(), roots.end()};
    const sema::analyze_options opts{.check_all     = true,
                                     .index         = true,
                                     .test_all      = true,
                                     .library_tests = wants_library_tests(roots),
                                     .emit          = false,
                                     .cancel        = cancel};
    sema::layer                 analyzed{ctx_,
                                         sema::layer_input{.modules = std::move(lowered),
                                                           .roots   = programs,
                                                           .revised = std::move(revisions)},
                                         opts,
                                         under};
    if (analyzed.result().cancelled) { return revised::CANCELLED; }
    if (analyzed.result().misfit) { return revised::MISFIT; }

    // The parent's tables first, so indexing reads the types of names declared outside the bodies
    for (const auto root : roots) {
        const auto& before{*manager_.revised_from(root->path)};
        if (!carry_results(before, *root, *manager_.shift_of(root->path), manager_)) {
            return revised::MISFIT;
        }
    }
    record(analyzed.result(), analyzed.modules(), roots);
    return revised::DONE;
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
    sema::analyze_options opts{.check_all     = true,
                               .index         = true,
                               .test_all      = true,
                               .library_tests = wants_library_tests(roots),
                               .emit          = false,
                               .cancel        = cancel};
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
    const bool tested{wants_library_tests(roots)};
    // Names are indexed once Sema typed what they declare, so each use reads that type
    for (auto& item : lowered) {
        sema::astgen::index_names(item);
        checked_.insert(item.source.get());
        if (!tested && in_library(*item.source)) { untested_.insert(item.source.get()); }
    }
    // What no analysis reached is found from the names above, in any of the modules
    for (auto& item : lowered) { sema::index_unread_names(*item.source, manager_); }

    // A parent's module is sealed, so what this analysis found in it is kept beside it
    const auto shown_by{[&](const auto& d) -> stdx::option<mod::module_t&> {
        return d.origin().and_then(
            [&](const mod::module_t& m) { return manager_.find_file_module(m.path); });
    }};
    // What was reported in a revised module's old text is shown where that text is now
    const auto placed{[&](auto& d) {
        const auto origin{d.origin()};
        const auto before{origin ? manager_.revised_from(origin->path) : stdx::none};
        if (!before || before.get() != origin.get()) { return; }
        const auto& after{*manager_.find_file_module(origin->path)};
        if (auto moved{carried(d, *before, after, *manager_.shift_of(after.path), manager_)}) {
            d = std::move(*moved);
        }
    }};
    for (auto& w : out.warnings) {
        placed(w);
        const auto owner{shown_by(w)};
        if (owner && !manager_.owns(*owner)) {
            parent_reports_[owner->path].warnings.emplace_back(std::move(w));
            continue;
        }
        owner.value_or(*roots.front()).warnings.emplace_back(std::move(w));
    }
    for (auto& d : out.diagnostics) {
        placed(d);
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
