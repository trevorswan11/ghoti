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
    ankerl::unordered_dense::map<std::string, std::vector<source_span>> spans_by_file;
    const auto add{[&](const located_span& at) {
        auto& spans{spans_by_file[path_utils::display(at.path)]};
        if (!std::ranges::contains(spans, at.span)) { spans.emplace_back(at.span); }
    }};
    for (const auto& name : rename.names) { add(name); }
    for (const auto& mention : rename.doc_mentions) { add(mention); }

    std::vector<std::pair<std::filesystem::path, std::string>> out;
    for (const auto& [path, module] : manager) {
        const auto spans{spans_by_file.find(path_utils::display(path))};
        if (spans == spans_by_file.end()) { continue; }
        std::string text{std::string_view{module->source}};
        auto        ordered{spans->second};
        // Last first, so each replacement leaves the earlier offsets alone
        std::ranges::sort(ordered, [](const source_span& a, const source_span& b) {
            return a.start.line != b.start.line ? a.start.line > b.start.line
                                                : a.start.column > b.start.column;
        });
        for (const auto& span : ordered) {
            const auto start{lsp::offset_of(text, span.start)};
            text.replace(start, lsp::offset_of(text, span.end) - start, new_name);
        }
        out.emplace_back(path, std::move(text));
    }
    return out;
}

} // namespace ghoti::tests
