#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/hover.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/navigation.hh"
#include "driver/cmd/lsp/occurrences.hh"
#include "driver/cmd/lsp/regions.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using lsp::completion_place;

// Two functions and a type that each declare an `'a` of their own
constexpr std::string_view SOURCE{
    "const Words = struct<'a, 'b: 'a> {\n"
    "    text: []'a u8,\n"
    "    rest: []'b u8,\n"
    "    owned: []'self u8,\n"
    "    pub const first = fn<'x>(&'x self, by: &'x u8): []'a u8 { _ = by; return self.text; };\n"
    "};\n"
    "const pick = fn<'a>(x: &'a i32, _: &i32): &'a i32 { let y: &'a i32 = x; return y; };\n"
    "const name: []'static u8 = \"it's\";\n"
    "const run = fn(f: fn<'q>(x: &'q i32): &'q i32, x: &i32): i32 { return *f(x); };\n"};

[[nodiscard]] auto starts(const std::vector<source_span>& spans) -> std::vector<source_location> {
    std::vector<source_location> out;
    for (const auto& span : spans) { out.emplace_back(span.start); }
    return out;
}

[[nodiscard]] auto names_at(std::string_view source, source_location at)
    -> std::vector<std::string_view> {
    const lsp::region_table       table{source};
    std::vector<std::string_view> out;
    for (const auto& region : table.in_force(at)) { out.emplace_back(region->name); }
    return out;
}

struct fixture {
    mod::overlay_loader                 loader;
    std::filesystem::path               path{"test_regions.gh"};
    stdx::box<lsp::analysis_session>    session;
    gsl::not_null<const mod::module_t*> module;

    explicit fixture(std::string_view source = SOURCE)
        : session{[&] {
              CHECK(loader.add(path, std::string{source}));
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr);
          }()},
          module{UNWRAP(session->analyze(path)).get()} {}
};

// The context at the end of `text`
[[nodiscard]] auto place_at_end(std::string_view text) -> completion_place {
    const auto line{static_cast<usize>(std::ranges::count(text, '\n'))};
    const auto last{text.rfind('\n')};
    const auto column{last == std::string_view::npos ? text.size() : text.size() - last - 1};
    return lsp::completion_context_at(text, {line, column}).place;
}

} // namespace

TEST_CASE("a region is named only within what declares it") {
    const lsp::region_table table{SOURCE};
    // The struct's `'a`, from its list, its fields and a method's result
    const std::vector<source_location> in_struct{{0, 21}, {0, 29}, {1, 12}, {4, 54}};
    for (const auto at : in_struct) {
        CAPTURE(at.line, at.column);
        CHECK(starts(table.written_at(at)) == in_struct);
    }
    const std::vector<source_location> in_function{{6, 16}, {6, 24}, {6, 43}, {6, 60}};
    CHECK(starts(table.written_at({6, 25})) == in_function);
    // One a function type declares ends with the type
    CHECK(starts(table.written_at({8, 21})) ==
          std::vector<source_location>{{8, 21}, {8, 29}, {8, 39}});
    CHECK(starts(table.written_at({7, 14})) == std::vector<source_location>{{7, 14}});
    CHECK(table.written_at({6, 0}).empty());
}

TEST_CASE("the regions in force are the innermost first") {
    using names = std::vector<std::string_view>;
    CHECK(names_at(SOURCE, {4, 62}) == names{"x", "a", "b"});
    CHECK(names_at(SOURCE, {6, 50}) == names{"a"});
    CHECK(names_at(SOURCE, {7, 0}).empty());
    CHECK(names_at(SOURCE, {8, 48}).empty());
    // A file still being typed has them too
    CHECK(names_at("const f = fn<'a, 'b: 'a>(x: &'", {0, 30}) == names{"a", "b"});
    CHECK(names_at("impl<'r>(T: type) Show for Words<'r> { const s = fn(&self): &'", {0, 62}) ==
          names{"r"});
    CHECK(names_at("const f = fn<'a, 'b>(x: &'a T): U where 'a: 'b, 'b: 'a { let y: &'", {0, 67}) ==
          names{"a", "b"});
    // Nor does a list of regions, an attribute or a function type end what it is written in
    CHECK(names_at("const f = fn<'a, 'b>(p: Pair<'a, 'b>): Pair<'a, 'b> { let y: &'", {0, 64}) ==
          names{"a", "b"});
    CHECK(names_at("const f = fn<'a>(@[releases] p: []mut u8): &'a u8 { @[testing] let y: &'",
                   {0, 72}) == names{"a"});
    CHECK(names_at("const f = fn(): fn<'a>(p: &'a u8): &'a u8 { let y: &'", {0, 53}).empty());
    CHECK(names_at("const f = fn(g: impl (I + Fn<'s>(p: &'", {0, 38}) == names{"s"});
    // A return type's own braces aren't the body
    CHECK(names_at("const f = fn<'a>(x: &'a T): struct { y: &'a T } { let y: &'", {0, 60}) ==
          names{"a"});
}

TEST_CASE("every use is found past an attribute and a list of regions") {
    const auto count{[](std::string_view source, source_location at) {
        return lsp::region_table{source}.written_at(at).size();
    }};
    CHECK(count("const f = fn<'a, 'b>(p: Pair<'a, 'b>): Pair<'a, 'b> { let q: &'b u8 = p.b; };",
                {0, 17}) == 4);
    CHECK(count("const f = fn<'a>(@[releases] p: []'a mut u8, q: &'a u8): &'a u8 { return q; };",
                {0, 13}) == 4);
    CHECK(count("const f = fn(g: dyn (Fn<'s>(p: &'s i32): &'s i32)): void {};", {0, 24}) == 3);
}

TEST_CASE("definition and highlights follow a region") {
    const fixture f;
    const auto&   manager{f.session->get_manager()};
    const auto    found{UNWRAP(lsp::definition_target_at(manager, *f.module, {6, 44}))};
    CHECK(found.name.span == source_span{{6, 16}, {6, 18}});
    CHECK(found.origin == source_span{{6, 43}, {6, 45}});
    CHECK_FALSE(lsp::definition_target_at(manager, *f.module, {7, 15}));

    const auto lit = lsp::document_highlights(manager, *f.module, {6, 61});
    REQUIRE(lit.size() == 4);
    // Only the list writes it
    CHECK(read<usize>(lit[0]["kind"]) == 3);
    CHECK(read<usize>(lit[1]["kind"]) == 2);
}

TEST_CASE("a rename of a region changes every place that names it") {
    const fixture f;
    const auto    target{UNWRAP(UNWRAP(lsp::region_rename_at(*f.module, {6, 44})))};
    CHECK(target.name == "a");
    CHECK(target.origin == source_span{{6, 44}, {6, 45}});
    // With its quote or without
    for (const std::string_view name : {"elem", "'elem"}) {
        const auto edits{UNWRAP(lsp::region_rename_edits(*f.module, target, name))};
        REQUIRE(edits.size() == 4);
        CHECK(edits[0].at.span == source_span{{6, 17}, {6, 18}});
        CHECK(edits[0].text == "elem");
    }
    for (const std::string_view name : {"", "'", "two words", "1st", "static", "'self"}) {
        CAPTURE(name);
        CHECK_FALSE(lsp::region_rename_edits(*f.module, target, name));
    }

    // One in force around it, inside it or beside it in the list can't share its name
    const auto method{UNWRAP(UNWRAP(lsp::region_rename_at(*f.module, {4, 25})))};
    CHECK_FALSE(lsp::region_rename_edits(*f.module, method, "a"));
    const auto outer{UNWRAP(UNWRAP(lsp::region_rename_at(*f.module, {0, 22})))};
    CHECK_FALSE(lsp::region_rename_edits(*f.module, outer, "x"));
    CHECK_FALSE(lsp::region_rename_edits(*f.module, outer, "b"));
    CHECK(lsp::region_rename_edits(*f.module, outer, "q"));

    CHECK_FALSE(lsp::region_rename_at(*f.module, {7, 15}));
    CHECK_FALSE(UNWRAP(lsp::region_rename_at(*f.module, {6, 6})));
}

TEST_CASE("a hover on a region says what it outlives") {
    const fixture             f;
    const lsp::relation_index relations{f.session->get_manager()};
    const auto                shown{[&](source_location at) {
        const lsp::hover_context context{
            .manager   = &f.session->get_manager(),
            .ctx       = &f.session->get_ctx(),
            .relations = [&] -> const lsp::relation_index& { return relations; },
            .markdown  = true,
        };
        const auto hover = lsp::hover_at(context, *f.module, at).value_or(lsp::json{});
        return hover.is_null() ? std::string{} : read<std::string>(hover["contents"]["value"]);
    }};
    CHECK(shown({2, 13}).starts_with("```ghoti\n'b: 'a\n```"));
    CHECK(shown({7, 16}).contains("what lives as long as the program"));
    CHECK(shown({3, 14}).contains("the memory a value owns"));
}

TEST_CASE("a completion context tells a region from a character") {
    for (const std::string_view text : {"const f = fn<'a>(x: &'",
                                        "const f = fn<'a>(x: &'a",
                                        "const f = fn<'a>(x: []'",
                                        "const f = fn<'a>(x: [:0]'",
                                        "const f = fn<'a>(x: Words<'",
                                        "const f = fn<'a, 'b>(x: Pair<'a, '",
                                        "const f = fn<'a, 'b: '",
                                        "const f = fn<'a>(x: &dyn (I + '",
                                        "const f = fn<'a>(x: T): void where '",
                                        "const f = fn(x: T): void where T: I + '",
                                        "const f = fn<'a>(x: []&'",
                                        "const f = fn<'a, 'b>(x: T): void where 'a: '"}) {
        CAPTURE(text);
        CHECK(place_at_end(text) == completion_place::REGION);
    }
    for (const std::string_view text : {"const c = '",
                                        "const c = 'a",
                                        "const c = f('a', '",
                                        "const c = x == '",
                                        "const c = x < '",
                                        "const c = 'a' + '",
                                        "const c = f(x + '",
                                        "const c = x & '",
                                        "const c = xs[0] & '",
                                        "const f = fn<'"}) {
        CAPTURE(text);
        CHECK(place_at_end(text) == completion_place::NOWHERE);
    }
    CHECK(lsp::completion_context_at("const c = 'a' + 'b';", {0, 17}).place ==
          completion_place::NOWHERE);
    // What a later quote on the line makes a character is still one being typed
    CHECK(lsp::completion_context_at("const f = fn<'a>(x: &' T, y: &'a T): void {};", {0, 22})
              .place == completion_place::REGION);
}

TEST_CASE("ghoti lsp completes, finds and renames a region") {
    lsp_session session;
    const auto  uri{lsp_session::document_uri("regions.gh")};
    session.open(
        uri,
        "const f = fn<'${list}long, 'b>(x: &'l$typed long i32, y: &'b i32): &'${use}long i32 "
        "{ _ = y; return x; };\n"
        "const S = struct { x: []'$field };\n");
    const auto labels{[&](std::string_view marker) {
        const auto answer = session.request("textDocument/completion", session.at(uri, marker));
        std::vector<std::string> out;
        for (const auto item : answer["result"]["items"]) {
            out.emplace_back(read<std::string>(item["label"]));
        }
        return out;
    }};
    CHECK(labels("typed") == std::vector<std::string>{"'long", "'b", "'static"});
    CHECK(labels("field") == std::vector<std::string>{"'self", "'static"});

    // A client sorts by `sortText`, which keeps the innermost first
    session.change(
        uri,
        "const S = struct<'a> { x: &'a u8, const f = fn<'z>(self, y: &'$inner z u8): u8 "
        "{ return *y; }; };\n"
        "const T = struct { x: u8 };\n"
        "impl std.Drop for T { const f = fn(self, t: auto): void where T: '$bound {}; }\n");
    const auto answer = session.request("textDocument/completion", session.at(uri, "inner"));
    std::vector<std::pair<std::string, std::string>> sorted;
    for (const auto item : answer["result"]["items"]) {
        sorted.emplace_back(read<std::string>(item["sortText"]), read<std::string>(item["label"]));
    }
    std::ranges::sort(sorted);
    REQUIRE(sorted.size() >= 2);
    CHECK(sorted[0].second == "'z");
    CHECK(sorted[1].second == "'a");
    CHECK(std::ranges::contains(labels("bound"), "'self"));

    session.change(uri,
                   "const f = fn<'${list}long>(x: &'long i32): &'${use}long i32 { return x; };\n"
                   "const n: []'${fixed}static u8 = \"\";\n");
    const auto uses =
        session.request("textDocument/references",
                        session.at(uri, "use", {{"context", {{"includeDeclaration", false}}}}));
    CHECK(uses["result"].size() == 2);
    const auto all =
        session.request("textDocument/references",
                        session.at(uri, "use", {{"context", {{"includeDeclaration", true}}}}));
    CHECK(all["result"].size() == 3);

    const auto prepared = session.request("textDocument/prepareRename", session.at(uri, "use"));
    CHECK(read<std::string>(prepared["result"]["placeholder"]) == "long");
    const auto renamed =
        session.request("textDocument/rename", session.at(uri, "use", {{"newName", "'r"}}));
    CHECK(renamed["result"].dump().contains("\"newText\":\"r\""));
    const auto refused = session.request("textDocument/prepareRename", session.at(uri, "fixed"));
    CHECK(refused.contains("error"));
}

} // namespace ghoti::tests
