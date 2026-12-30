#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/import_completion.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// The item of `items` labeled `label`
[[nodiscard]] auto labeled(lsp::json_view items, std::string_view label)
    -> stdx::option<lsp::json> {
    for (const auto item : items) {
        if (item.value("label", "") == label) { return lsp::json{item}; }
    }
    return stdx::none;
}

} // namespace

TEST_CASE("a name another module declares is offered by its path, with the import it needs") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"test_importable.gh"};
    CHECK(loader.add("far.gh",
                     "pub const reach_far = fn(): i32 { return 1; };\n"
                     "pub const ReachType = struct { v: i32 };\n"
                     "const reach_private = 2;\n"));
    CHECK(loader.add("near.gh",
                     "import \"far.gh\" as far;\n"
                     "import std;\n"
                     "pub const reach_near = far.reach_far() + 1;\n"
                     "pub const is_valid_near = std.mem.is_valid_align(8);\n"));
    constexpr std::string_view source{"import \"near.gh\" as near;\n"
                                      "pub const main = fn(): i32 {\n"
                                      "    let n: Rea = 0;\n"
                                      "    return rea + is_valid_al;\n"
                                      "};\n"};
    CHECK(loader.add(path, std::string{source}));

    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    const auto offered{[&](source_location target) {
        return lsp::importable_completions(
            session->get_manager(), *module, lsp::completion_context_at(source, target));
    }};

    // After `rea`: one through the alias the file has, one from a file it doesn't import
    const auto values = offered({3, 14});
    INFO(values.dump());
    const auto near = UNWRAP(labeled(values, "reach_near"));
    CHECK(near.value("insertText", "") == "near.reach_near");
    CHECK_FALSE(near.contains("additionalTextEdits"));

    const auto far = UNWRAP(labeled(values, "reach_far"));
    CHECK(far.value("insertText", "") == "far.reach_far");
    CHECK(far.value("detail", "") == "far.reach_far");
    const auto edits{far.member("additionalTextEdits")};
    REQUIRE(edits.size() == 1);
    CHECK(edits[0].value("newText", "") == "import \"far.gh\" as far;\n");
    // After the import the file already has
    CHECK(edits[0]["range"]["start"].value("line", 0) == 1);
    CHECK(far.member("data").contains("key"));

    // Nothing private, and a type too since a type is a value
    CHECK_FALSE(labeled(values, "reach_private"));
    CHECK(labeled(values, "ReachType"));

    // After `Rea`, where only a type fits
    const auto types = offered({2, 14});
    INFO(types.dump());
    CHECK(labeled(types, "ReachType"));
    CHECK_FALSE(labeled(types, "reach_far"));

    // After `is_valid_al`: a std module by its path, with `import std;`
    const auto from_std = offered({3, 28});
    INFO(from_std.dump());
    const auto align = UNWRAP(labeled(from_std, "is_valid_align"));
    CHECK(align.value("insertText", "") == "std.mem.is_valid_align");
    CHECK(align.member("additionalTextEdits")[0].value("newText", "") == "import std;\n");

    // One letter is too little to search every module by
    CHECK(lsp::importable_completions(
              session->get_manager(), *module, lsp::completion_context_at("    r", {0, 5}))
              .empty());
}

TEST_CASE("a long completion list is cut to what the word can match, the nearest first") {
    auto items = lsp::json::array();
    for (usize i{0}; i < 300; ++i) {
        items.push_back(
            {{"label", fmt::format("name{:03}", i)}, {"sortText", fmt::format("9name{:03}", i)}});
    }
    items.push_back({{"label", "@nearBuiltin"}, {"sortText", "0near"}});

    // Few enough goes through whole, as the client was told it would or wouldn't
    auto short_list = lsp::json::array();
    short_list.push_back({{"label", "one"}});
    const auto whole = lsp::completion_list(short_list.view(), "zz", false);
    CHECK_FALSE(whole.value("isIncomplete", true));
    CHECK(whole.member("items").size() == 1);
    const auto asking = lsp::completion_list(short_list.view(), "", true);
    CHECK(asking.value("isIncomplete", false));

    // Too many is cut, and says so for the client to ask again
    const auto cut = lsp::completion_list(items.view(), "n", false);
    CHECK(cut.value("isIncomplete", false));
    CHECK(cut.member("items").size() == 200);
    CHECK(cut.member("items")[0].value("label", "") == "@nearBuiltin");

    const auto narrowed = lsp::completion_list(items.view(), "name299", false);
    CHECK(narrowed.value("isIncomplete", false));
    CHECK(narrowed.member("items").size() == 1);
}

TEST_CASE("a folder with a `mod.gh` is imported by its name") {
    const tempdir dir{"lsp_directory_modules"};
    dir.write("geo/mod.gh",
              "pub const reach_folder = 1;\n"
              "pub(mod) const reach_inner = 2;\n"
              "pub(package) const reach_shared = 3;\n");
    dir.write("notes/other.gh", "pub const reach_other = 1;\n");
    dir.write("near.gh", "import geo;\npub const reach_near = geo.reach_folder;\n");
    dir.write("main.gh", "import \"near.gh\" as near;\npub const v = near.rea + rea;\n");
    const auto path{std::filesystem::weakly_canonical(dir.path / "main.gh")};

    mod::overlay_loader loader;
    auto                session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto          module{UNWRAP(session->analyze(path))};

    const auto names = lsp::import_name_completions(session->get_manager(), *module);
    CHECK(labeled(names, "std"));
    CHECK(labeled(names, "geo"));
    CHECK_FALSE(labeled(names, "notes"));

    const std::string_view source{module->source};
    const auto             offered = lsp::importable_completions(
        session->get_manager(), *module, lsp::completion_context_at(source, {1, 28}));
    const auto folder = UNWRAP(labeled(offered, "reach_folder"));
    CHECK(folder.value("insertText", "") == "geo.reach_folder");
    CHECK(folder.member("additionalTextEdits")[0].value("newText", "") == "import geo;\n");
    // Only what this file can use
    CHECK(labeled(offered, "reach_shared"));
    CHECK_FALSE(labeled(offered, "reach_inner"));
}

} // namespace ghoti::tests
