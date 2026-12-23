#include "driver/cmd/lsp/document_store.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/ostream.h>
#include <gsl/pointers>
#include <magic_enum/magic_enum.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "module/error.hh"
#include "module/module.hh"

namespace ghoti::lsp {

namespace {

[[nodiscard]] auto shared(stdx::box<analysis_snapshot> snapshot) -> stdx::rc<analysis_snapshot> {
    return stdx::rc<analysis_snapshot>{snapshot.release()};
}

} // namespace

auto document_store::register_known_root(const std::filesystem::path& path) -> bool {
    auto normalized{loader_.normalize(path)};
    if (!normalized) { return false; }
    if (std::ranges::find(known_roots_, *normalized) != known_roots_.end()) { return false; }
    known_roots_.emplace_back(std::move(*normalized));
    return true;
}

auto document_store::edit(const std::filesystem::path& path, const std::string& text) -> void {
    PROFILE_FUNCTION();
    if (auto res{loader_.add(path, text)}; !res) {
        fmt::println(error_stream_,
                     "lsp: failed to overlay '{}': {}",
                     path.string(),
                     magic_enum::enum_name(res.error()));
        return;
    }
    register_known_root(path);
    ++revision_;
}

auto document_store::add_known_roots(const std::vector<std::filesystem::path>& paths) -> void {
    for (const auto& path : paths) { register_known_root(path); }
    ++revision_;
}

auto document_store::replace_known_roots(const std::vector<std::filesystem::path>& paths) -> void {
    known_roots_.clear();
    for (const auto& path : loader_.overlaid_paths()) { register_known_root(path); }
    for (const auto& path : paths) { register_known_root(path); }
    ++revision_;
}

auto document_store::configure(stdx::rc<const analysis_config> config) -> void {
    if (*config == *config_) { return; }
    config_ = std::move(config);
    ++revision_;
}

auto document_store::disk_changed(const std::vector<std::filesystem::path>& created,
                                  const std::vector<std::filesystem::path>& deleted) -> void {
    for (const auto& path : created) { register_known_root(path); }
    const auto open{loader_.overlaid_paths()};
    for (const auto& path : deleted) {
        const auto normalized{loader_.normalize(path)};
        if (!normalized || std::ranges::contains(open, *normalized)) { continue; }
        std::erase(known_roots_, *normalized);
    }
    ++revision_;
}

auto document_store::close(const std::filesystem::path& path) -> void {
    loader_.remove(path);
    ++revision_;
}

auto document_store::text_of(const std::filesystem::path& path) -> stdx::option<std::string> {
    PROFILE_FUNCTION();
    auto text{loader_.load(path)};
    if (!text) { return stdx::none; }
    return std::move(*text);
}

auto document_store::inputs() const -> analysis_inputs {
    PROFILE_FUNCTION();
    return {.revision   = revision_,
            .files      = loader_,
            .roots      = known_roots_,
            .open_roots = loader_.overlaid_paths(),
            .config     = config_};
}

auto document_store::install(stdx::box<analysis_snapshot> snapshot) -> stdx::rc<analysis_snapshot> {
    return install(shared(std::move(snapshot)));
}

auto document_store::install(stdx::rc<analysis_snapshot> snapshot) -> stdx::rc<analysis_snapshot> {
    PROFILE_FUNCTION();
    // A complete analysis of a revision also replaces the open documents' one before it
    const bool same{snapshot_ && snapshot->revision() == snapshot_->revision()};
    const auto newer{!snapshot_ || snapshot->revision() > snapshot_->revision() ||
                     (same && snapshot->complete() && !snapshot_->complete()) ||
                     (same && snapshot->complete() && !snapshot->under() && snapshot_->under())};
    if (!newer) { return snapshot; }

    // Clears diagnostics for files dropped since last full pass; open-only passes clear none
    pending_diagnostics_ = snapshot->diagnostics();
    if (snapshot->complete()) {
        for (const auto& path : reached_) {
            if (!snapshot->workspace_index().contains(path)) {
                pending_diagnostics_.emplace_back(path, json::array());
            }
        }
        reached_.clear();
        for (const auto& [path, entries] : snapshot->workspace_index()) {
            reached_.emplace_back(path);
        }
    }
    return std::exchange(snapshot_, std::move(snapshot));
}

auto document_store::snapshot() noexcept -> stdx::option<analysis_snapshot&> {
    if (!snapshot_) { return stdx::none; }
    return *snapshot_;
}

auto document_store::is_current() const noexcept -> bool {
    return snapshot_ ? snapshot_->revision() == revision_ : revision_ == 0;
}

auto document_store::take_pending_diagnostics() -> touched_modules {
    return std::exchange(pending_diagnostics_, {});
}

auto document_store::rebuild_if_dirty() -> void {
    if (is_current()) { return; }
    install(*analysis_snapshot::build(inputs(), parse_cache_, error_stream_));
}

auto document_store::current() -> analysis_snapshot& {
    rebuild_if_dirty();
    if (!snapshot_) { install(*analysis_snapshot::build(inputs(), parse_cache_, error_stream_)); }
    return *snapshot_;
}

auto document_store::update(const std::filesystem::path& path, std::string text)
    -> touched_modules {
    edit(path, std::move(text));
    rebuild_if_dirty();
    return take_pending_diagnostics();
}

auto document_store::seed_known_roots(std::vector<std::filesystem::path> paths) -> touched_modules {
    add_known_roots(std::move(paths));
    rebuild_if_dirty();
    return take_pending_diagnostics();
}

auto document_store::analyze(const std::filesystem::path& path)
    -> stdx::result<gsl::not_null<mod::module_t*>, mod::diagnostic> {
    if (const auto module{current().module_of(path)}) { return module.get(); }
    return mod::make_mod_err(mod::error::PATH_DOES_NOT_EXIST);
}

auto document_store::manager() -> const mod::module_manager& { return current().manager(); }

auto document_store::workspace_symbols(std::string_view query) -> json {
    return current().workspace_symbols(query);
}

} // namespace ghoti::lsp
