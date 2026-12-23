#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/occurrences.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"
#include <catch2/catch_message.hpp>
#include <gsl/pointers>

namespace ghoti::tests {

namespace {

constexpr std::string_view SOURCE{
    "const Shape = interface { pub const area = fn(&self): i32; };\n"
    "const Box = struct { w: i32 };\n"
    "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
    "const total = fn(s: &impl Shape): i32 { return s.area(); };\n"
    "pub const main = fn(): i32 {\n"
    "    let b = Box{ .w = 2 };\n"
    "    let mut n: Box = b;\n"
    "    n = b;\n"
    "    return b.area() + total(&n);\n"
    "};\n"};

struct fixture {
    mod::overlay_loader                 loader;
    std::filesystem::path               path{"test_occurrences.gh"};
    stdx::box<lsp::analysis_session>    session;
    gsl::not_null<const mod::module_t*> module;

    fixture()
        : session{[&] {
              CHECK(loader.add(path, std::string{SOURCE}));
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr);
          }()},
          module{UNWRAP(session->analyze(path)).get()} {}

    [[nodiscard]] auto references_at(source_location at, bool declarations) const
        -> std::vector<located_span> {
        const auto&                manager{session->get_manager()};
        const lsp::reference_index references{manager};
        const lsp::relation_index  relations{manager};
        const auto                 symbol{UNWRAP(lsp::symbol_at(manager, *module, at))};
        return lsp::related_references(manager, references, relations, symbol, declarations);
    }
};

[[nodiscard]] auto lists(const std::vector<located_span>& found, source_location start) -> bool {
    return std::ranges::any_of(found, [&](const auto& at) { return at.span.start == start; });
}

} // namespace

TEST_CASE("references on an interface member list its implementations and their calls") {
    const fixture f;
    const auto    found{f.references_at({0, 36}, true)};
    CHECK(lists(found, {0, 36}));
    // The impl's method, the call through the bound and the call on the type
    CHECK(lists(found, {2, 31}));
    CHECK(lists(found, {3, 49}));
    CHECK(lists(found, {8, 13}));

    // Each place once, the declaration too
    auto sorted{found};
    std::ranges::sort(sorted, {}, [](const auto& at) { return at.span.start; });
    CHECK(std::ranges::adjacent_find(sorted) == sorted.end());
}

TEST_CASE("references on an impl method list the interface member and the calls through it") {
    const fixture f;
    const auto    found{f.references_at({2, 31}, false)};
    CHECK(lists(found, {8, 13}));
    CHECK(lists(found, {3, 49}));
    CHECK_FALSE(lists(found, {2, 31}));
}

TEST_CASE("each use is classified as a read, write, call or type use") {
    fixture     f;
    const auto& manager{f.session->get_manager()};
    const auto  uses{f.references_at({6, 12}, false)};
    const auto  kinds{lsp::classify(manager, uses)};
    const auto  kind_at{[&](source_location start) {
        const auto found{std::ranges::find_if(
            kinds, [&](const auto& use) { return use.at.span.start == start; })};
        REQUIRE(found != kinds.end());
        return found->kind;
    }};
    CHECK(kind_at({7, 4}) == lsp::use_kind::WRITE);
    CHECK(kind_at({8, 29}) == lsp::use_kind::READ);

    const auto calls{lsp::classify(manager, f.references_at({0, 36}, false))};
    CHECK(std::ranges::any_of(calls,
                              [](const auto& use) { return use.kind == lsp::use_kind::CALL; }));
    const auto types{lsp::classify(manager, f.references_at({1, 6}, false))};
    CHECK(std::ranges::any_of(types,
                              [](const auto& use) { return use.kind == lsp::use_kind::TYPE; }));
}

TEST_CASE("document highlights mark the declaration and assignments as writes") {
    fixture    f;
    const auto highlights = lsp::document_highlights(f.session->get_manager(), *f.module, {8, 29});
    INFO(highlights.dump());
    REQUIRE(highlights.is_array());
    REQUIRE(highlights.size() == 3);
    const auto kind_at{[&](usize line) {
        for (const auto highlight : highlights) {
            if (read<usize>(highlight["range"]["start"]["line"]) == line) {
                return read<i64>(highlight["kind"]);
            }
        }
        return i64{0};
    }};
    CHECK(kind_at(6) == 3);
    CHECK(kind_at(7) == 3);
    CHECK(kind_at(8) == 2);

    // A name with no symbol leaves highlighting to the client
    CHECK(lsp::document_highlights(f.session->get_manager(), *f.module, {4, 0}).is_null());
}

TEST_CASE("ghoti lsp answers documentHighlight") {
    const auto  uri{lsp_session::document_uri("highlights.gh")};
    lsp_session session;
    session.open(uri,
                 "pub const main = fn(): i32 {\n"
                 "    let mut ${decl}total = 0;\n"
                 "    ${write}total += 1;\n"
                 "    return ${read}total;\n"
                 "};\n");
    const auto reply = session.request("textDocument/documentHighlight", session.at(uri, "read"));
    INFO(reply.dump());
    REQUIRE(reply["result"].is_array());
    CHECK(reply["result"].size() == 3);
    CHECK(reply["result"][0]["range"]["start"] == session.position("decl"));
    CHECK(read<i64>(reply["result"][0]["kind"]) == 3);
    CHECK(read<i64>(reply["result"][1]["kind"]) == 3);
    CHECK(read<i64>(reply["result"][2]["kind"]) == 2);
}

} // namespace ghoti::tests
