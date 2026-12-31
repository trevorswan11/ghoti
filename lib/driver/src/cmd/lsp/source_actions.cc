#include "driver/cmd/lsp/source_actions.hh"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The code of the warning an import nothing uses gets
constexpr std::string_view UNUSED{"UNUSED_DECLARATION"};

// One import statement as its lines are written, and what orders it among the others
struct import_line {
    usize       first; // The line it starts on
    usize       last;  // The line it ends on
    bool        from_file;
    bool        taken; // Takes names out of its module: `import std as .{ .|Option| }`
    std::string key;
    std::string text;
};

[[nodiscard]] auto lowered(std::string_view text) -> std::string {
    std::string out{text};
    std::ranges::transform(out, out.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<u8>(c)));
    });
    return out;
}

// The lines of `diagnostics` that an unused-name warning is on
[[nodiscard]] auto unused_lines(json_view diagnostics) -> ankerl::unordered_dense::set<usize> {
    ankerl::unordered_dense::set<usize> lines;
    for (const auto diagnostic : diagnostics) {
        if (diagnostic.value("code", "") != UNUSED) { continue; }
        const auto line{diagnostic.member("range").member("start").member("line")};
        if (const auto at{line.get_as_opt<usize>()}) { lines.insert(*at); }
    }
    return lines;
}

// Every top-level import of `module`, in the order written
[[nodiscard]] auto imports_of(const mod::module_t& module) -> std::vector<import_line> {
    std::vector<import_line> out;
    const auto&              tree{module.ast};
    for (const auto root : tree.get_roots()) {
        const auto import_node{tree.get_as_opt<ast::import_stmt>(root)};
        if (!import_node) { continue; }
        const auto  first{tree.location_of(root).line};
        const auto  last{tree.end_location_of(root).line};
        std::string text;
        for (auto line{first}; line <= last; ++line) {
            text += fmt::format("{}\n", module.source.line_text(line).value_or(""));
        }
        const auto file{tree.get_as_opt<ast::string_expr>(import_node->payload)};
        const auto library{tree.get_as_opt<ast::identifier_expr>(import_node->payload)};
        out.emplace_back<import_line>({
            .first     = first,
            .last      = last,
            .from_file = file.has_value(),
            .taken     = import_node->taken.has_value(),
            .key       = lowered(file      ? file->value
                                 : library ? library->name
                                           : std::string_view{}),
            .text      = std::move(text),
        });
    }
    return out;
}

} // namespace

auto organize_imports_action(const mod::module_t& module,
                             const std::string&   uri,
                             json_view            diagnostics) -> json {
    PROFILE_FUNCTION();
    const auto imports{imports_of(module)};
    const auto unused{unused_lines(diagnostics)};
    auto       edits = json::array();

    // A run is the imports with nothing between them, which a comment or a blank line ends
    for (usize start{0}; start < imports.size();) {
        auto end{start + 1};
        while (end < imports.size() && imports[end].first == imports[end - 1].last + 1) { ++end; }

        std::vector<import_line> kept;
        std::string              before;
        for (auto i{start}; i < end; ++i) {
            before += imports[i].text;
            const bool repeated{std::ranges::contains(kept, imports[i].text, &import_line::text)};
            // An unused name of several an import takes doesn't leave the others unused
            const bool dropped{!imports[i].taken && unused.contains(imports[i].first)};
            if (!repeated && !dropped) { kept.emplace_back(imports[i]); }
        }
        std::ranges::stable_sort(
            kept, {}, [](const import_line& line) { return std::tuple{line.from_file, line.key}; });

        std::string after;
        for (const auto& line : kept) { after += line.text; }
        if (after != before) {
            const std::string_view source{module.source};
            edits.push_back({
                {"range",
                 {{"start", client_position(source, {imports[start].first, 0})},
                  {"end", client_position(source, {imports[end - 1].last + 1, 0})}}},
                {"newText", std::move(after)},
            });
        }
        start = end;
    }
    if (edits.empty()) { return nullptr; }

    auto changes = json::object();
    changes.set(uri, std::move(edits));
    return {
        {"title", "Organize imports"},
        {"kind", ORGANIZE_IMPORTS_KIND},
        {"edit", {{"changes", std::move(changes)}}},
    };
}

auto fix_all_action(const std::string& uri, json_view diagnostics) -> json {
    PROFILE_FUNCTION();
    // A position as one number that orders it, which a line this long doesn't exist to break
    constexpr usize LINE_WIDTH{1U << 20U};
    const auto      ordinal{[](json_view position) {
        return (position.value("line", usize{0}) * LINE_WIDTH) +
               position.value("character", usize{0});
    }};

    struct taken_span {
        usize start;
        usize end;
    };
    std::vector<taken_span> taken;
    auto                    edits = json::array();
    for (const auto diagnostic : diagnostics) {
        for (const auto fix : diagnostic.member("data").member("fixes")) {
            if (!fix.value("preferred", false)) { continue; }

            // A fix is taken whole or not at all, and only when every edit is in this file
            std::vector<taken_span> wanted;
            bool                    fits{true};
            for (const auto edit : fix.member("edits")) {
                const taken_span span{ordinal(edit.member("range").member("start")),
                                      ordinal(edit.member("range").member("end"))};
                fits = fits && !edit.contains("uri") &&
                       std::ranges::none_of(taken, [&](const taken_span& other) {
                           return span.start <= other.end && other.start <= span.end;
                       });
                wanted.emplace_back(span);
            }
            if (!fits || wanted.empty()) { continue; }
            taken.append_range(wanted);
            for (const auto edit : fix.member("edits")) { edits.push_back(json{edit}); }
        }
    }
    if (edits.empty()) { return nullptr; }

    auto changes = json::object();
    changes.set(uri, std::move(edits));
    return {
        {"title", "Fix all auto-fixable problems"},
        {"kind", FIX_ALL_KIND},
        {"edit", {{"changes", std::move(changes)}}},
    };
}

} // namespace ghoti::lsp
