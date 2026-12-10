#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"

namespace ghoti::tests {

// Each file a rename touches, with its text after the rename's edits
[[nodiscard]] inline auto renamed_sources(const mod::module_manager& manager,
                                          const lsp::rename_target&  rename,
                                          std::string_view           new_name)
    -> std::vector<std::pair<std::filesystem::path, std::string>> {
    using change = std::pair<source_span, std::string>;
    ankerl::unordered_dense::map<std::string, std::vector<change>> changes_by_file;
    for (auto& edit : lsp::rename_edits(rename, new_name)) {
        auto&      changes{changes_by_file[path_utils::display(edit.at.path)]};
        const bool seen{
            std::ranges::any_of(changes, [&](const change& c) { return c.first == edit.at.span; })};
        if (!seen) { changes.emplace_back(edit.at.span, std::move(edit.text)); }
    }

    std::vector<std::pair<std::filesystem::path, std::string>> out;
    for (const auto& [path, module] : manager) {
        const auto changes{changes_by_file.find(path_utils::display(path))};
        if (changes == changes_by_file.end()) { continue; }
        std::string text{std::string_view{module->source}};
        auto        ordered{changes->second};
        // Last first, so each replacement leaves the earlier offsets alone
        std::ranges::sort(ordered, [](const change& a, const change& b) {
            return a.first.start.line != b.first.start.line
                       ? a.first.start.line > b.first.start.line
                       : a.first.start.column > b.first.start.column;
        });
        for (const auto& [span, replacement] : ordered) {
            const auto start{lsp::offset_of(text, span.start)};
            text.replace(start, lsp::offset_of(text, span.end) - start, replacement);
        }
        out.emplace_back(path, std::move(text));
    }
    return out;
}

} // namespace ghoti::tests
