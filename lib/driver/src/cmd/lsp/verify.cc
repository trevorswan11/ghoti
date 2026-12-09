#include "driver/cmd/lsp/verify.hh"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/profiler.hh>

#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"

namespace ghoti::lsp {

namespace {

// Each of a file's diagnostics as text, sorted
[[nodiscard]] auto reported(const touched_modules& all, const std::filesystem::path& file)
    -> std::vector<std::string> {
    std::vector<std::string> shown;
    for (const auto& [path, diagnostics] : all) {
        if (path != file) { continue; }
        for (const auto& diagnostic : diagnostics) { shown.emplace_back(diagnostic.dump()); }
    }
    std::ranges::sort(shown);
    return shown;
}

// Each of a file's workspace symbols as text, sorted
[[nodiscard]] auto declared(const workspace_map& index, const std::filesystem::path& file)
    -> std::vector<std::string> {
    std::vector<std::string> shown;
    if (const auto found{index.find(file)}; found != index.end()) {
        for (const auto& symbol : found->second) {
            shown.emplace_back(fmt::format("symbol {} at {}:{}",
                                           symbol.name,
                                           symbol.range.start.line + 1,
                                           symbol.range.start.column + 1));
        }
    }
    std::ranges::sort(shown);
    return shown;
}

// A line for each entry only one of two sorted lists holds
[[nodiscard]] auto differences(const std::filesystem::path&    file,
                               const std::vector<std::string>& layered,
                               const std::vector<std::string>& fresh) -> std::vector<std::string> {
    std::vector<std::string> out;
    const auto               only{[&](const auto& in, const auto& not_in, std::string_view who) {
        std::vector<std::string> alone;
        std::ranges::set_difference(in, not_in, std::back_inserter(alone));
        for (const auto& entry : alone) {
            out.emplace_back(
                fmt::format("{}: only the {} analysis has {}", file.generic_string(), who, entry));
        }
    }};
    only(layered, fresh, "incremental");
    only(fresh, layered, "fresh");
    return out;
}

} // namespace

auto incremental_differences(const analysis_snapshot& layered, const analysis_snapshot& fresh)
    -> std::vector<std::string> {
    PROFILE_FUNCTION();
    // The files the fresh analysis read are the ones both answer for
    std::vector<std::filesystem::path> files;
    for (const auto& [file, diagnostics] : fresh.diagnostics()) { files.emplace_back(file); }
    for (const auto& [file, symbols] : fresh.workspace_index()) { files.emplace_back(file); }
    std::ranges::sort(files);
    const auto repeated{std::ranges::unique(files)};
    files.erase(repeated.begin(), repeated.end());

    std::vector<std::string> out;
    for (const auto& file : files) {
        out.append_range(differences(
            file, reported(layered.diagnostics(), file), reported(fresh.diagnostics(), file)));
        out.append_range(differences(file,
                                     declared(layered.workspace_index(), file),
                                     declared(fresh.workspace_index(), file)));
    }
    return out;
}

} // namespace ghoti::lsp
