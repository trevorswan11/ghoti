#include "driver/cmd/lsp/verify.hh"

#include <algorithm>
#include <cctype>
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
#include "driver/cmd/lsp/position_index.hh"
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

// A type as hover shows it, without the scope numbers that tell same-named symbols apart, which
// depend on the order modules were analyzed in
[[nodiscard]] auto shown_type(const sema::type& type, analysis_snapshot& snapshot) -> std::string {
    const auto  text{type.to_string(snapshot.ctx().user_type_names)};
    std::string out;
    for (usize i{0}; i < text.size(); ++i) {
        const bool starts{text[i] == 'm' &&
                          (i == 0 || !std::isalnum(static_cast<u8>(text[i - 1])))};
        usize      digits{i + 1};
        while (starts && digits < text.size() && std::isdigit(static_cast<u8>(text[digits]))) {
            ++digits;
        }
        if (starts && digits > i + 1 && digits < text.size() && text[digits] == '.') {
            i = digits;
            continue;
        }
        out.push_back(text[i]);
    }
    return out;
}

// Every few names both analyses typed in `file` whose types differ, as hover shows them. A
// generic's body is typed by whichever instance analysis reached first, and a written type can
// name a generic's parameter, so only expressions' names outside instances are compared
[[nodiscard]] auto typed_differently(analysis_snapshot&           layered,
                                     analysis_snapshot&           fresh,
                                     const std::filesystem::path& file)
    -> std::vector<std::string> {
    constexpr usize EVERY{5};
    const auto      ours{layered.module_of(file)};
    const auto      theirs{fresh.module_of(file)};
    if (!ours || !theirs) { return {}; }

    std::vector<std::string> out;
    const auto               names{theirs->index.occurrences()};
    for (usize i{0}; i < names.size(); i += EVERY) {
        const auto& name{names[i]};
        const auto  node{name.node()};
        if (!node || theirs->index.per_instance(node->get_index()) ||
            ours->index.per_instance(node->get_index())) {
            continue;
        }

        // A name only one side has is a symbol difference, and one only one side typed is a
        // matter of how much each analysis reached
        const auto found{ours->index.at(name.span.start)};
        const auto expected{type_of(*theirs, name)};
        const auto actual{found ? type_of(*ours, *found) : stdx::none};
        if (!expected || !actual) { continue; }

        const auto want{shown_type(*expected, fresh)};
        const auto got{shown_type(*actual, layered)};
        if (want == got) { continue; }
        out.emplace_back(fmt::format("{}:{}:{}: the incremental analysis types a name {}, the "
                                     "fresh one {}",
                                     file.generic_string(),
                                     name.span.start.line + 1,
                                     name.span.start.column + 1,
                                     got,
                                     want));
    }
    return out;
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

auto incremental_differences(analysis_snapshot& layered, analysis_snapshot& fresh)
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
        out.append_range(typed_differently(layered, fresh, file));
    }
    return out;
}

} // namespace ghoti::lsp
