#include "driver/cmd/lsp/snapshot.hh"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <mutex>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/module/error.hh"
#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"
#include "support/string_utils.hh"

namespace ghoti::lsp {

auto analysis_inputs::open_only() const -> stdx::option<analysis_inputs> {
    const auto closed{std::ranges::any_of(roots, [&](const auto& root) {
        return std::ranges::find(open_roots, root) == open_roots.end();
    })};
    if (open_roots.empty() || !closed) { return stdx::none; }
    return analysis_inputs{.revision   = revision,
                           .files      = files,
                           .roots      = open_roots,
                           .open_roots = open_roots,
                           .complete   = false};
}

analysis_snapshot::analysis_snapshot(u64                 revision,
                                     bool                complete,
                                     mod::overlay_loader files,
                                     std::ostream&       error_stream,
                                     mod::parse_cache&   cache,
                                     shared_base         base) noexcept
    : revision_{revision}, complete_{complete}, files_{std::move(files)}, base_{std::move(base)},
      session_{
          base_ ? stdx::make_box<analysis_session>(files_, error_stream, cache, (*base_)->session())
                : stdx::make_box<analysis_session>(files_, error_stream, cache)} {}

auto analysis_snapshot::build(analysis_inputs                        inputs,
                              mod::parse_cache&                      cache,
                              std::ostream&                          error_stream,
                              stdx::option<const std::atomic<bool>&> cancel,
                              shared_base base) -> stdx::option<stdx::box<analysis_snapshot>> {
    PROFILE_FUNCTION();
    const auto cancelled{[cancel] { return cancel && cancel->load(std::memory_order_relaxed); }};

    auto  snapshot{stdx::make_box<analysis_snapshot>(inputs.revision,
                                                     inputs.complete,
                                                     std::move(inputs.files),
                                                     error_stream,
                                                     cache,
                                                     std::move(base))};
    auto& session{*snapshot->session_};

    // One analysis covers every root, so a module many of them import is checked once
    for (const auto& [root, error] : session.analyze_all(inputs.roots, cancel)) {
        // A root whose file is gone (deleted, or its drive unmounted) is kept for when it returns
        if (error.get_error() != mod::error::PATH_DOES_NOT_EXIST) {
            fmt::println(
                error_stream, "lsp: failed to reanalyze known root '{}': {}", root.string(), error);
        }
    }
    if (cancelled()) { return stdx::none; }

    // Only what this analysis reached is indexed
    const auto&              manager{session.get_manager()};
    const source_text_lookup lookup{
        [&manager](const std::filesystem::path& path) -> stdx::option<const source_file&> {
            const auto found{manager.find_loaded(path)};
            if (!found) { return stdx::none; }
            return found->source;
        }};
    PROFILE_SCOPE("lsp: index symbols and diagnostics");
    for (const auto& [mod_path, mod] : manager) {
        snapshot->workspace_index_[mod_path] = module_workspace_symbols(*mod);
        snapshot->diagnostics_.emplace_back(mod_path, to_lsp_diagnostics(*mod, lookup));
    }
    snapshot->adopt_base(lookup);

    // Only an analysis of every root knows which parses no file needs, the base's among them
    if (inputs.complete) {
        cache.retain([&snapshot](const std::filesystem::path& path) {
            const auto in_base{snapshot->base_ && (*snapshot->base_)->holds(path)};
            return !in_base && snapshot->workspace_index_.contains(path);
        });
    }
    return snapshot;
}

auto analysis_snapshot::reached_std() const -> bool {
    return std::as_const(*session_).get_manager().find_loaded_library_module("std").has_value();
}

auto analysis_snapshot::adopt_base(const source_text_lookup& lookup) -> void {
    if (!base_) { return; }
    PROFILE_FUNCTION();
    const auto& base{**base_};
    for (const auto& [path, symbols] : base.workspace_index()) {
        workspace_index_.try_emplace(path, symbols);
    }

    // A base module shows its own diagnostics and what this analysis reported inside it
    const auto& reported{session_->parent_reports_of()};
    for (const auto& [path, own] : base.diagnostics()) {
        const auto more{reported.find(path)};
        const auto module{more == reported.end() ? stdx::none : manager().find_loaded(path)};
        if (!module) {
            diagnostics_.emplace_back(path, own);
            continue;
        }
        diagnostics_.emplace_back(path, to_lsp_diagnostics(*module, lookup, more->second));
    }
}

auto analysis_snapshot::module_of(const std::filesystem::path& path)
    -> stdx::option<mod::module_t&> {
    return session_->get_manager().find_file_module(path);
}

auto analysis_snapshot::source_of(const std::filesystem::path& path)
    -> stdx::option<const source_file&> {
    // A module's path is canonical, and the builtin module's isn't a file's
    if (const auto module{module_of(path)}) { return module->source; }
    const auto found{session_->get_manager().find_loaded(path)};
    if (!found) { return stdx::none; }
    return found->source;
}

auto analysis_snapshot::references() -> const reference_index& {
    std::call_once(references_found_, [this] { references_.emplace(manager()); });
    return *references_;
}

auto analysis_snapshot::workspace_symbols(std::string_view query) -> json {
    PROFILE_FUNCTION();
    struct match {
        i64                                          score;
        gsl::not_null<const std::filesystem::path*>  path;
        gsl::not_null<const workspace_symbol_entry*> entry;
    };
    std::vector<match> matches;
    for (const auto& [path, entries] : workspace_index_) {
        for (const auto& entry : entries) {
            if (const auto score{string_utils::fuzzy_score(entry.name, query)}) {
                matches.emplace_back(*score, &path, &entry);
            }
        }
    }

    // Only the best are converted, by score and then by name, so the answer stays the same
    const auto best{std::min(matches.size(), MAX_WORKSPACE_SYMBOLS)};
    std::ranges::partial_sort(matches,
                              matches.begin() + static_cast<std::ptrdiff_t>(best),
                              [](const match& a, const match& b) {
                                  if (a.score != b.score) { return a.score > b.score; }
                                  if (a.entry->name != b.entry->name) {
                                      return a.entry->name < b.entry->name;
                                  }
                                  return *a.path < *b.path;
                              });

    auto                                                             out = json::array();
    ankerl::unordered_dense::map<std::filesystem::path, std::string> uris;
    for (const auto& found : gsl::span<const match>{matches}.first(best)) {
        auto uri{uris.find(*found.path)};
        if (uri == uris.end()) {
            uri = uris.try_emplace(*found.path, path_utils::path_to_uri(*found.path)).first;
        }
        out.push_back({
            {"name", found.entry->name},
            {"kind", std::to_underlying(found.entry->kind)},
            {
                "location",
                {
                    {"uri", uri->second},
                    {"range",
                     range_of(found.entry->range, source_of(*found.path).value_or(empty_source()))},
                },
            },
        });
    }
    return out;
}

} // namespace ghoti::lsp
