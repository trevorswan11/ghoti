#include <algorithm>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <gsl/pointers>
#include <stdx/memory.hh>

#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/hierarchy.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/lsp_session.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view SOURCE{
    "const Shape = interface { pub const area = fn(&self): i32; };\n"
    "const Solid = interface : Shape { pub const volume = fn(&self): i32; };\n"
    "const Box = struct { w: i32 };\n"
    "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
    "impl Solid for Box { pub const volume = fn(&self): i32 { return twice(self.w); }; }\n"
    "const twice = fn(n: i32): i32 { return n + n; };\n"
    "const report = fn(b: &Box): i32 { return twice(b.w) + b.volume(); };\n"
    "pub const main = fn(): i32 { let b = Box{ .w = 2 }; return report(&b) + twice(1); };\n"};

struct fixture {
    mod::overlay_loader                 loader;
    stdx::box<lsp::analysis_session>    session;
    gsl::not_null<const mod::module_t*> module;

    fixture()
        : session{[&] {
              CHECK(loader.add("hierarchy.gh", std::string{SOURCE}));
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr);
          }()},
          module{UNWRAP(session->analyze("hierarchy.gh")).get()} {}

    [[nodiscard]] auto symbol(source_location at) const -> sema::index::symbol_ref {
        return UNWRAP(lsp::symbol_at(session->get_manager(), *module, at));
    }
};

[[nodiscard]] auto names_of(const auto& entries) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& entry : entries) {
        if constexpr (requires { entry.entry; }) {
            names.emplace_back(entry.entry.name);
        } else {
            names.emplace_back(entry.name);
        }
    }
    std::ranges::sort(names);
    return names;
}

} // namespace

TEST_CASE("the call hierarchy lists who calls a function and what it calls") {
    fixture                    f;
    const auto&                manager{f.session->get_manager()};
    const lsp::reference_index references{manager};

    const auto twice{lsp::call_entry(f.symbol({5, 6}))};
    REQUIRE(twice);
    CHECK(twice->kind == lsp::symbol_kind::FUNCTION);
    CHECK(twice->detail == "fn(n: i32): i32");

    // `report`, `main` and the impl's `volume` each call it, `main` once
    const auto incoming{lsp::incoming_calls(manager, references, f.symbol({5, 6}))};
    CHECK(names_of(incoming) == std::vector<std::string>{"main", "report", "volume"});
    const auto from_main{
        std::ranges::find(incoming, "main", [](const auto& call) { return call.entry.name; })};
    REQUIRE(from_main != incoming.end());
    CHECK(from_main->at.size() == 1);

    const auto outgoing{lsp::outgoing_calls(manager, f.symbol({6, 6}))};
    CHECK(names_of(outgoing) == std::vector<std::string>{"twice", "volume"});

    // A method is one
    const auto volume{lsp::call_entry(f.symbol({4, 31}))};
    REQUIRE(volume);
    CHECK(volume->kind == lsp::symbol_kind::METHOD);
}

TEST_CASE("the type hierarchy goes from an interface to what requires and implements it") {
    fixture                   f;
    const auto&               manager{f.session->get_manager()};
    const lsp::relation_index relations{manager};

    CHECK(lsp::type_entry(f.symbol({0, 6}))->kind == lsp::symbol_kind::INTERFACE);
    CHECK(lsp::type_entry(f.symbol({2, 6}))->kind == lsp::symbol_kind::STRUCT);
    CHECK_FALSE(lsp::type_entry(f.symbol({5, 6})));

    // `Shape` is implemented by `Box` and required by `Solid`
    CHECK(names_of(lsp::subtypes(manager, relations, f.symbol({0, 6}))) ==
          std::vector<std::string>{"Box", "Solid"});
    // `Solid` requires `Shape`, and `Box` implements both
    CHECK(names_of(lsp::supertypes(manager, relations, f.symbol({1, 6}))) ==
          std::vector<std::string>{"Shape"});
    CHECK(names_of(lsp::supertypes(manager, relations, f.symbol({2, 6}))) ==
          std::vector<std::string>{"Shape", "Solid"});
    CHECK(lsp::subtypes(manager, relations, f.symbol({2, 6})).empty());
}

TEST_CASE("ghoti lsp answers the call and type hierarchy requests") {
    const auto  uri{lsp_session::document_uri("hierarchy_session.gh")};
    lsp_session session;
    session.open(uri,
                 "const ${shape}Shape = interface { pub const area = fn(&self): i32; };\n"
                 "const Box = struct { w: i32 };\n"
                 "impl Shape for Box { pub const area = fn(&self): i32 { return self.w; }; }\n"
                 "const ${twice}twice = fn(n: i32): i32 { return n + n; };\n"
                 "pub const main = fn(): i32 { return twice(1); };\n");

    const auto prepared =
        session.request("textDocument/prepareCallHierarchy", session.at(uri, "twice"));
    INFO(prepared.dump());
    REQUIRE(prepared["result"].is_array());
    const auto item = lsp::json{prepared["result"][0]};
    CHECK(item["name"] == "twice");
    CHECK(item["selectionRange"]["start"] == session.position("twice"));

    const auto incoming = session.request("callHierarchy/incomingCalls", {{"item", item}});
    INFO(incoming.dump());
    REQUIRE(incoming["result"].size() == 1);
    CHECK(incoming["result"][0]["from"]["name"] == "main");
    CHECK(incoming["result"][0]["fromRanges"].size() == 1);

    const auto shape =
        session.request("textDocument/prepareTypeHierarchy", session.at(uri, "shape"));
    INFO(shape.dump());
    REQUIRE(shape["result"].is_array());
    const auto subtypes =
        session.request("typeHierarchy/subtypes", {{"item", lsp::json{shape["result"][0]}}});
    INFO(subtypes.dump());
    REQUIRE(subtypes["result"].size() == 1);
    CHECK(subtypes["result"][0]["name"] == "Box");
}

} // namespace ghoti::tests
