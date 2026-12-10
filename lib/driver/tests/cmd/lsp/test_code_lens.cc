#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"

namespace ghoti::tests {

TEST_CASE("ghoti lsp counts each pub declaration's uses and an interface's implementations") {
    lsp_session session;
    const auto  uri{lsp_session::document_uri("code_lens.gh")};
    session.open(uri,
                 "pub const Shape = interface { pub const area = fn(&self): i32; };\n"
                 "const Box = struct { w: i32 };\n"
                 "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
                 "pub const twice = fn(n: i32): i32 { return n + n; };\n"
                 "const hidden = 1;\n"
                 "pub const main = fn(): i32 { return twice(twice(hidden)); };\n");

    const auto response =
        session.request("textDocument/codeLens", {{"textDocument", {{"uri", uri}}}});
    std::vector<std::string> titles;
    const auto               lenses{response["result"]};
    for (usize i{0}; i < lenses.size(); ++i) {
        const auto lens{lenses[i]};
        titles.push_back(std::to_string(read<usize>(lens["range"]["start"]["line"])) + " " +
                         read<std::string>(lens["command"]["title"]));
        CHECK(lens["command"]["command"] == "ghoti.showReferences");
        CHECK(lens["command"]["arguments"][2].size() ==
              std::stoul(read<std::string>(lens["command"]["title"])));
    }
    CHECK(titles == std::vector<std::string>{
                        "0 1 reference",
                        "0 1 implementation",
                        "2 0 references",
                        "3 2 references",
                        "5 0 references",
                    });

    const auto executed =
        session.request("workspace/executeCommand",
                        {{"command", "ghoti.showReferences"}, {"arguments", lsp::json::array()}});
    CHECK(executed.contains("result"));
    const auto unknown =
        session.request("workspace/executeCommand", {{"command", "ghoti.nothing"}});
    CHECK(unknown.contains("error"));
}

} // namespace ghoti::tests
