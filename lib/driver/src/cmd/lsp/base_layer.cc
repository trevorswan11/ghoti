#include "driver/cmd/lsp/base_layer.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"
#include "module/module.hh"
#include "module/overlay_loader.hh"
#include "module/parse_cache.hh"
#include "sema/astgen/astgen.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

namespace {

[[nodiscard]] auto is_set(stdx::option<const std::atomic<bool>&> cancel) -> bool {
    return cancel && cancel->load(std::memory_order_relaxed);
}

} // namespace

base_layer::base_layer(mod::overlay_loader             files,
                       std::ostream&                   error_stream,
                       mod::parse_cache&               cache,
                       stdx::rc<const analysis_config> config) noexcept
    : files_{std::move(files)}, config_{std::move(config)},
      session_{stdx::make_box<analysis_session>(files_, error_stream, cache, *config_)} {
    // The base is std whoever's workspace it serves, so it can't say which of its files are theirs
    session_->defer_library_unused();
    if (!config_->library_tests) { session_->skip_library_tests(); }
}

auto base_layer::build(const mod::overlay_loader&             files,
                       mod::parse_cache&                      cache,
                       std::ostream&                          error_stream,
                       stdx::option<const std::atomic<bool>&> cancel,
                       const stdx::rc<const analysis_config>& config)
    -> stdx::option<stdx::box<base_layer>> {
    PROFILE_FUNCTION();
    auto       base{stdx::make_box<base_layer>(files, error_stream, cache, config)};
    const auto root{base->session_->get_manager().try_get_library_module("std")};
    if (!root) { return stdx::none; }

    const std::array roots{*root};
    auto             lowered{base->session_->lower(roots, cancel)};
    if (is_set(cancel)) { return stdx::none; }

    // An edited file and everything importing it are analyzed above the base instead
    auto edited{edited_among(lowered, base->files_)};
    if (!edited.empty()) {
        const auto kept{base->unedited_among(lowered, edited)};
        if (kept.empty()) { return stdx::none; }

        // Loading only what's kept leaves the rest out of the base's module table
        base = stdx::make_box<base_layer>(files, error_stream, cache, config);
        std::vector<gsl::not_null<mod::module_t*>> kept_roots;
        for (const auto& path : kept) {
            const auto loaded{base->session_->get_manager().try_get_file_module(path)};
            if (loaded) { kept_roots.emplace_back(*loaded); }
        }
        lowered = base->session_->lower(kept_roots, cancel);
        if (is_set(cancel)) { return stdx::none; }
        base->edited_ = std::move(edited);
    }

    if (!base->finish(std::move(lowered), cancel)) { return stdx::none; }
    return base;
}

auto base_layer::edited_among(gsl::span<const sema::astgen::lowered_module> lowered,
                              const mod::overlay_loader&                    files) -> edited_files {
    edited_files        edited;
    mod::overlay_loader disk;
    for (const auto& item : lowered) {
        const auto& path{item.source->path};
        const auto  open{files.overlay_of(path)};
        if (!open) { continue; }

        const auto saved{disk.load(path)};
        if (!saved) {
            edited.try_emplace(path, stdx::none);
        } else if (*saved != *open) {
            edited.try_emplace(path, *saved);
        }
    }
    return edited;
}

auto base_layer::unedited_among(gsl::span<const sema::astgen::lowered_module> lowered,
                                const edited_files& edited) -> std::vector<std::filesystem::path> {
    auto&                                               manager{session_->get_manager()};
    ankerl::unordered_dense::set<std::filesystem::path> reached;
    for (const auto& [path, saved] : edited) { reached.emplace(path); }

    const auto imports_reached{[&](const sema::astgen::lowered_module& item) {
        return std::ranges::any_of(item.result.uir.imports(), [&](const auto& import) {
            const auto imported{import.path ? manager.find_file_module(*import.path) : stdx::none};
            return imported && reached.contains(imported->path);
        });
    }};

    // Each pass reaches one import further out, until a pass finds nothing new
    for (auto grew{true}; grew;) {
        grew = false;
        for (const auto& item : lowered) {
            if (reached.contains(item.source->path) || !imports_reached(item)) { continue; }
            reached.emplace(item.source->path);
            grew = true;
        }
    }

    std::vector<std::filesystem::path> kept;
    for (const auto& item : lowered) {
        if (!reached.contains(item.source->path)) { kept.emplace_back(item.source->path); }
    }
    return kept;
}

auto base_layer::finish(std::vector<sema::astgen::lowered_module> lowered,
                        stdx::option<const std::atomic<bool>&>    cancel) -> bool {
    PROFILE_FUNCTION();
    // Stamps are the disk's own, which a file open with its saved text still answers to
    mod::overlay_loader                        disk;
    std::vector<gsl::not_null<mod::module_t*>> roots;
    for (const auto& item : lowered) {
        roots.emplace_back(item.source);
        held_.emplace_back<held_file>({item.source.get(), disk.stamp_of(item.source->path)});
    }
    if (!session_->freeze(std::move(lowered), roots, cancel)) { return false; }

    const auto&              manager{session_->get_manager()};
    const source_text_lookup lookup{
        [&manager](const std::filesystem::path& path) -> stdx::option<const source_file&> {
            const auto found{manager.find_loaded(path)};
            if (!found) { return stdx::none; }
            return found->source;
        }};
    for (const auto& [path, mod] : manager) {
        workspace_index_[path] = module_workspace_symbols(*mod);
        diagnostics_.emplace_back(path, to_lsp_diagnostics(*mod, lookup));
    }
    return true;
}

auto base_layer::serves(mod::overlay_loader&                   files,
                        const stdx::rc<const analysis_config>& config) const -> bool {
    PROFILE_FUNCTION();
    if (config != config_ && !(*config == *config_)) { return false; }
    for (const auto& held : held_) {
        const auto open{files.overlay_of(held.module->path)};
        const auto same{open ? std::string_view{*open} == std::string_view{held.module->source}
                             : files.stamp_of(held.module->path) == held.stamp};
        if (!same) { return false; }
    }

    // A file closed or changed back to its saved text can join the base again
    return std::ranges::all_of(edited_, [&](const auto& entry) {
        const auto open{files.overlay_of(entry.first)};
        return open && !(entry.second && *entry.second == *open);
    });
}

auto base_cache::held(mod::overlay_loader&                   files,
                      const stdx::rc<const analysis_config>& config) const -> shared_base {
    if (held_ && (*held_)->serves(files, config)) { return held_; }
    return stdx::none;
}

auto base_cache::hold(stdx::option<stdx::box<base_layer>> built) -> void {
    held_.reset();
    if (!built) { return; }
    ++builds_;
    held_.emplace(stdx::rc<base_layer>{built->release()});
}

auto base_cache::serving(mod::overlay_loader&                   files,
                         mod::parse_cache&                      cache,
                         std::ostream&                          error_stream,
                         stdx::option<const std::atomic<bool>&> cancel,
                         const stdx::rc<const analysis_config>& config) -> shared_base {
    if (auto kept{held(files, config)}) { return kept; }

    auto built{base_layer::build(files, cache, error_stream, cancel, config)};
    if (is_set(cancel)) { return stdx::none; }
    hold(std::move(built));
    return held_;
}

base_builder::base_builder(std::ostream& error_stream)
    : error_stream_{error_stream}, thread_{[this](const std::stop_token& stop) { run(stop); }} {}

base_builder::~base_builder() {
    // Stops a build underway at its next declaration instead of waiting for it to finish
    stopping_.store(true, std::memory_order_relaxed);
    thread_.request_stop();
}

auto base_builder::held(mod::overlay_loader& files, const stdx::rc<const analysis_config>& config)
    -> shared_base {
    PROFILE_FUNCTION();
    const std::scoped_lock lock{mutex_};
    return bases_.held(files, config);
}

auto base_builder::want(const mod::overlay_loader&             files,
                        const stdx::rc<const analysis_config>& config) -> void {
    {
        const std::scoped_lock lock{mutex_};
        wanted_        = files;
        wanted_config_ = config;
    }
    wake_.notify_one();
}

auto base_builder::wait_until_idle() -> void {
    std::unique_lock lock{mutex_};
    idle_.wait(lock, [this] { return !wanted_ && !building_; });
}

auto base_builder::run(const std::stop_token& stop) -> void {
    while (true) {
        stdx::option<mod::overlay_loader> files;
        stdx::rc<const analysis_config>   config;
        {
            std::unique_lock lock{mutex_};
            if (!wake_.wait(lock, stop, [this] { return wanted_.has_value(); })) { return; }
            files     = std::exchange(wanted_, stdx::none);
            config    = wanted_config_;
            building_ = true;
        }

        auto built{base_layer::build(*files, parse_cache_, error_stream_, &stopping_, config)};
        {
            const std::scoped_lock lock{mutex_};
            if (!stopping_.load(std::memory_order_relaxed)) { bases_.hold(std::move(built)); }
            // Files asked for meanwhile that this base already serves need no build of their own
            if (wanted_ && bases_.held(*wanted_, wanted_config_)) { wanted_.reset(); }
            building_ = false;
        }
        idle_.notify_all();
    }
}

} // namespace ghoti::lsp
