#include "driver/cmd/lsp/code_actions.hh"

#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include <ankerl/unordered_dense.h>

#include <stdx/profiler.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/import_completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/rpc.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// The code of the diagnostic a name nothing declares gets
constexpr std::string_view UNDECLARED{"UNDECLARED_IDENTIFIER"};

} // namespace

auto code_actions(const std::string& uri, json_view diagnostics) -> request_result<json> {
    PROFILE_FUNCTION();
    auto out = json::array();
    for (const auto diagnostic : diagnostics) {
        for (const auto fix : diagnostic.member("data").member("fixes")) {
            const auto title{fix.member("title").get_as_opt<std::string>()};
            const auto edits{fix.member("edits")};
            if (!title || !edits.is_array()) {
                return invalid_params("a fix has a title and edits");
            }

            // An edit goes to the diagnostic's own file unless it names another
            ankerl::unordered_dense::map<std::string, json> by_file;
            for (const auto edit : edits) {
                auto& list{
                    by_file.try_emplace(edit.value("uri", uri), json::array()).first->second};
                list.push_back({{"range", json{edit.member("range")}},
                                {"newText", edit.value("newText", "")}});
            }
            auto changes = json::object();
            for (auto& [file, list] : by_file) { changes.set(file, std::move(list)); }
            out.push_back({
                {"title", *title},
                {"kind", "quickfix"},
                {"diagnostics", json::array({json{diagnostic}})},
                {"isPreferred", fix.value("preferred", false)},
                {"edit", {{"changes", std::move(changes)}}},
            });
        }
    }
    return out;
}

auto import_actions(const mod::module_manager&         manager,
                    const mod::module_t&               module,
                    const std::string&                 uri,
                    json_view                          diagnostics,
                    stdx::option<const sema::context&> ctx) -> json {
    PROFILE_FUNCTION();
    auto out = json::array();
    for (const auto diagnostic : diagnostics) {
        if (diagnostic.value("code", "") != UNDECLARED) { continue; }
        const auto start{
            source_position(module.source, diagnostic.member("range").member("start"))};
        if (!start) { continue; }

        // The diagnostic may point at the name's first character alone, so the word is read here
        const std::string_view text{module.source};
        const auto             from{offset_of(text, *start)};
        auto                   to{from};
        while (to < text.size() && is_word_char(text[to])) { ++to; }
        const auto            name{text.substr(from, to - from)};
        const source_location end{start->line, start->column + name.size()};
        const json            written = {{"start", client_position(text, *start)},
                                         {"end", client_position(text, end)}};

        // The search is completion's, held to the names that are exactly the one written
        const completion_context context{.place = completion_place::NAME, .word = name};
        for (const auto item : importable_completions(manager, module, context, ctx)) {
            if (item.value("label", "") != name) { continue; }
            const auto path{item.value("insertText", "")};
            auto       edits = json::array();
            edits.push_back({{"range", json{written.view()}}, {"newText", path}});
            for (const auto import_edit : item.member("additionalTextEdits")) {
                edits.push_back(json{import_edit});
            }
            auto changes = json::object();
            changes.set(uri, std::move(edits));
            out.push_back({
                {"title", fmt::format("Use '{}'", path)},
                {"kind", "quickfix"},
                {"diagnostics", json::array({json{diagnostic}})},
                {"edit", {{"changes", std::move(changes)}}},
            });
        }
    }
    return out;
}

} // namespace ghoti::lsp
