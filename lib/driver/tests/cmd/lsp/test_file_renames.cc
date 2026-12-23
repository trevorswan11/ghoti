#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/file_renames.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// `a.gh` imports `lib/b.gh`, which imports `c.gh` beside `a.gh`
struct fixture {
    mod::overlay_loader              loader;
    stdx::box<lsp::analysis_session> session;
    std::filesystem::path            a;
    std::filesystem::path            b;

    fixture()
        : session{[&] {
              CHECK(loader.add("renames/a.gh",
                               "import \"lib/b.gh\" as b;\n"
                               "pub const main = fn(): i32 { return b.value; };\n"));
              CHECK(loader.add("renames/lib/b.gh",
                               "import \"../c.gh\" as c;\n"
                               "pub const value = c.base;\n"));
              CHECK(loader.add("renames/c.gh", "pub const base = 1;\n"));
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr);
          }()} {
        const auto module{UNWRAP(session->analyze("renames/a.gh"))};
        a = module->path;
        b = (a.parent_path() / "lib" / "b.gh").lexically_normal();
    }

    [[nodiscard]] auto edits(std::vector<lsp::moved_path> moves) const
        -> std::vector<lsp::import_edit> {
        return lsp::import_edits(session->get_manager(), moves);
    }
};

[[nodiscard]] auto text_in(const std::vector<lsp::import_edit>& edits,
                           const std::filesystem::path&         file) -> std::string {
    const auto found{std::ranges::find(edits, file, [](const auto& edit) { return edit.at.path; })};
    return found == edits.end() ? std::string{} : found->text;
}

} // namespace

TEST_CASE("a moved file or folder lands where its destination says") {
    const std::vector<lsp::moved_path> moves{{.from = "/w/lib/b.gh", .to = "/w/util/b.gh"},
                                             {.from = "/w/old", .to = "/w/new"}};
    CHECK(lsp::moved_to("/w/lib/b.gh", moves) == "/w/util/b.gh");
    CHECK(lsp::moved_to("/w/old/deep/x.gh", moves) == "/w/new/deep/x.gh");
    CHECK(lsp::moved_to("/w/older/x.gh", moves) == "/w/older/x.gh");
    CHECK(lsp::moved_to("/w/a.gh", moves) == "/w/a.gh");
}

TEST_CASE("moving a file updates the imports of it, and its own imports when its folder changes") {
    const fixture f;

    // Within the same depth only the importer's path changes
    const auto renamed{
        f.edits({{.from = f.b, .to = f.b.parent_path().parent_path() / "util" / "b.gh"}})};
    CHECK(text_in(renamed, f.a) == "util/b.gh");
    CHECK(text_in(renamed, f.b).empty());

    // One level deeper, the moved file's own import climbs one more folder
    const auto deeper{
        f.edits({{.from = f.b, .to = f.b.parent_path().parent_path() / "pkg" / "lib" / "b.gh"}})};
    CHECK(text_in(deeper, f.a) == "pkg/lib/b.gh");
    CHECK(text_in(deeper, f.b) == "../../c.gh");
}

TEST_CASE("moving a folder updates the imports of every file in it") {
    const fixture f;
    const auto    lib{f.b.parent_path()};
    const auto    moved{f.edits({{.from = lib, .to = lib.parent_path() / "pkg" / "lib"}})};
    CHECK(text_in(moved, f.a) == "pkg/lib/b.gh");
    CHECK(text_in(moved, f.b) == "../../c.gh");
}

TEST_CASE("ghoti lsp answers willRenameFiles with the import edits") {
    lsp_session session;
    const auto  a{lsp_session::document_uri("will_rename/a.gh")};
    const auto  b{lsp_session::document_uri("will_rename/lib/b.gh")};
    session.open(b, "pub const value = 1;\n");
    session.open(a,
                 "import \"lib/b.gh\" as b;\n"
                 "pub const main = fn(): i32 { return b.value; };\n");

    const auto reply = session.request(
        "workspace/willRenameFiles",
        {{"files",
          lsp::json::array({lsp::json{
              {"oldUri", b}, {"newUri", lsp_session::document_uri("will_rename/util/b.gh")}}})}});
    INFO(reply.dump());
    const auto edits{reply["result"]["changes"][a]};
    REQUIRE(edits.size() == 1);
    CHECK(edits[0]["newText"] == "util/b.gh");
    CHECK(read<i64>(edits[0]["range"]["start"]["character"]) == 8);
}

} // namespace ghoti::tests
