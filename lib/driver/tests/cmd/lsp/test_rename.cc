#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/rename.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SOURCE{"import \"rename_helper.gh\";\n"
                                  "pub const main = fn(xs: []i32): i32 {\n"
                                  "    let mut total: i32 = @intCast(xs.len);\n"
                                  "    for (xs) |each| {\n"
                                  "        total += each;\n"
                                  "    }\n"
                                  "    let maybe: builtin.Option(i32) = .of(3);\n"
                                  "    if (maybe) |inner| {\n"
                                  "        total += inner;\n"
                                  "    }\n"
                                  "    return total + rename_helper.value;\n"
                                  "};\n"};

// What renaming the symbol at `at` in `SOURCE` says: its name, or why it's refused
[[nodiscard]] auto rename_at(source_location at) -> std::string {
    mod::overlay_loader loader;
    CHECK(loader.add("rename_helper.gh", "pub const value = 1;\n"));
    CHECK(loader.add("rename_main.gh", std::string{SOURCE}));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze("rename_main.gh"))};
    const lsp::reference_index references{session->get_manager()};
    const auto                 target{lsp::rename_target_at(
        session->get_manager(), references, *module, at, [](const auto&) { return true; })};
    return target ? target->name : "refused: " + target.error();
}

} // namespace

TEST_CASE("rename takes locals, parameters and captures") {
    CHECK(rename_at({2, 12}) == "total");
    CHECK(rename_at({1, 20}) == "xs");
    CHECK(rename_at({3, 14}) == "each");
    CHECK(rename_at({4, 17}) == "each");
    CHECK(rename_at({7, 16}) == "inner");
}

TEST_CASE("rename refuses names whose uses it can't all find") {
    // `.len` on a slice is its own declaration in the index, and declares nothing a rename knows
    CHECK(rename_at({2, 37}).starts_with("refused"));
    // `import "x.gh";` names its module without an alias, and type positions can use it
    CHECK(rename_at({10, 19}).starts_with("refused"));
}

TEST_CASE("rename refuses a name an @cfg condition uses, since conditions aren't indexed") {
    mod::overlay_loader loader;
    CHECK(loader.add("rename_cfg.gh",
                     "pub const ENABLED = true;\n"
                     "@cfg (ENABLED) {\n"
                     "    pub const on = 1;\n"
                     "}\n"
                     "pub const main = fn(): i32 { return @intFromBool(ENABLED); };\n"));
    auto                       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto                 module{UNWRAP(session->analyze("rename_cfg.gh"))};
    const lsp::reference_index references{session->get_manager()};
    const auto                 target{lsp::rename_target_at(
        session->get_manager(), references, *module, {0, 10}, [](const auto&) { return true; })};
    REQUIRE_FALSE(target);
    CHECK(target.error().contains("@cfg"));
}

} // namespace ghoti::tests
