#include "driver/cmd/lsp/code_actions.hh"

#include <string>

#include <stdx/profiler.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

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

            auto changes = json::object();
            changes.set(uri, json{edits});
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

} // namespace ghoti::lsp
