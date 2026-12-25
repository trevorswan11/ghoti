#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/navigation.hh"
#include "driver/cmd/lsp/session.hh"
#include "helpers/json_read.hh"
#include "helpers/lsp_session.hh"
#include "module/overlay_loader.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view MAIN{
    "import \"nav_util.gh\" as util;\n"
    "const Box = struct { w: i32 };\n"
    "const grow = fn(b: &Box): i32 { return b.w + util.one(); };\n"
    "pub const main = fn(): i32 { let b = Box{ .w = 1 }; return grow(&b); };\n"};

constexpr std::string_view UTIL{"pub const one = fn(): i32 { return 1; };\n"};

// A session over `MAIN` beside the file it imports
struct navigation_fixture {
    mod::overlay_loader                 loader;
    stdx::box<lsp::analysis_session>    session;
    gsl::not_null<const mod::module_t*> module;
    std::filesystem::path               util;

    navigation_fixture()
        : session{[&] {
              CHECK(loader.add("nav_main.gh", std::string{MAIN}));
              CHECK(loader.add("nav_util.gh", std::string{UTIL}));
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr);
          }()},
          module{UNWRAP(session->analyze("nav_main.gh")).get()},
          util{std::filesystem::path{"nav_util.gh"}.filename()} {}
};

} // namespace

TEST_CASE("definition of an import's alias or path is the file it imports") {
    navigation_fixture fixture;
    const auto&        manager{fixture.session->get_manager()};

    const auto from_path{lsp::definition_target_at(manager, *fixture.module, {0, 9})};
    REQUIRE(from_path);
    CHECK(from_path->name.path.filename() == fixture.util);
    CHECK(from_path->name.span.start == source_location{0, 0});
    // The origin is the whole path string
    CHECK(from_path->origin.start == source_location{0, 7});

    const auto from_alias{lsp::definition_target_at(manager, *fixture.module, {2, 45})};
    REQUIRE(from_alias);
    CHECK(from_alias->name.path.filename() == fixture.util);
}

TEST_CASE("definition reaches the whole declaration around the name") {
    navigation_fixture fixture;
    const auto         found{
        lsp::definition_target_at(fixture.session->get_manager(), *fixture.module, {3, 59})};
    REQUIRE(found);
    CHECK(found->name.span.start == source_location{2, 6});
    CHECK(found->whole.span.start.line == 2);
    CHECK(found->whole.span.start.column <= 6);
    CHECK(found->whole.span.end.column > found->name.span.end.column);
    CHECK(found->origin.start == source_location{3, 59});
}

TEST_CASE("a method called with a field lent by reference is still the method") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"lent_field.gh"};
    CHECK(loader.add(path,
                     "const Raw = struct {\n"
                     "    pub const index_of = fn(&self, item: &i32): i32 { return *item; };\n"
                     "};\n"
                     "const Entry = struct {\n"
                     "    item: i32,\n"
                     "    raw: Raw,\n"
                     "    pub const find = fn(&self): i32 {\n"
                     "        return self.raw.index_of(self.item);\n"
                     "    };\n"
                     "};\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    REQUIRE(module->is_ok());

    // The lent field is named where it is written, and the method's name stays the method's
    const auto method{UNWRAP(lsp::definition_target_at(session->get_manager(), *module, {7, 24}))};
    CHECK(method.name.span.start == source_location{1, 14});
    const auto field{UNWRAP(lsp::definition_target_at(session->get_manager(), *module, {7, 38}))};
    CHECK(field.name.span.start == source_location{4, 4});
}

TEST_CASE("definition of a local type's name inside itself is its declaration") {
    mod::overlay_loader         loader;
    const std::filesystem::path path{"own_name.gh"};
    CHECK(loader.add(path,
                     "pub const main = fn(): i32 {\n"
                     "    const Node = struct { v: i32, next: ^Node };\n"
                     "    return @intCast(i32, @sizeOf(Node));\n"
                     "};\n"));
    auto       session{stdx::make_box<lsp::analysis_session>(loader, std::cerr)};
    const auto module{UNWRAP(session->analyze(path))};
    REQUIRE(module->is_ok());
    const auto found{UNWRAP(lsp::definition_target_at(session->get_manager(), *module, {1, 41}))};
    CHECK(found.name.span.start == source_location{1, 10});
}

TEST_CASE("type definition goes from a value to its type's declaration, through a pointer") {
    navigation_fixture fixture;
    const auto&        manager{fixture.session->get_manager()};

    const auto local{lsp::type_definition_at(manager, *fixture.module, {3, 33})};
    REQUIRE(local);
    CHECK(local->name.span.start == source_location{1, 6});

    const auto parameter{lsp::type_definition_at(manager, *fixture.module, {2, 16})};
    REQUIRE(parameter);
    CHECK(parameter->name.span.start == source_location{1, 6});

    // A number has no declaration to go to
    CHECK_FALSE(lsp::type_definition_at(manager, *fixture.module, {3, 47}));
}

TEST_CASE("each import path is a link to its file") {
    navigation_fixture fixture;
    const auto         links{lsp::import_links(fixture.session->get_manager(), *fixture.module)};
    REQUIRE(links.size() == 1);
    CHECK(links.front().target.filename() == fixture.util);
    CHECK(links.front().at.start == source_location{0, 7});
}

TEST_CASE("ghoti lsp answers navigation with links when the client takes them") {
    const auto  uri{lsp_session::document_uri("nav_links.gh")};
    lsp_session session{{.capabilities = {{"textDocument",
                                           {{"definition", {{"linkSupport", true}}},
                                            {"typeDefinition", {{"linkSupport", true}}}}}}}};
    session.open(
        uri,
        "const ${box}Box = struct { w: i32 };\n"
        "pub const main = fn(): i32 { let ${local}b = ${use}Box{ .w = 1 }; return b.w; };\n");

    const auto definition = session.request("textDocument/definition", session.at(uri, "use"));
    INFO(definition.dump());
    REQUIRE(definition["result"].is_array());
    const auto& link{definition["result"][0]};
    CHECK(link["targetSelectionRange"]["start"] == session.position("box"));
    CHECK(link["originSelectionRange"]["start"] == session.position("use"));
    CHECK(read<i64>(link["targetRange"]["end"]["character"]) >
          read<i64>(link["targetSelectionRange"]["end"]["character"]));

    const auto typed = session.request("textDocument/typeDefinition", session.at(uri, "local"));
    INFO(typed.dump());
    REQUIRE(typed["result"].is_array());
    CHECK(typed["result"][0]["targetSelectionRange"]["start"] == session.position("box"));

    // Without link support a declaration is a plain location
    const auto declaration = session.request("textDocument/declaration", session.at(uri, "use"));
    INFO(declaration.dump());
    CHECK(declaration["result"]["range"]["start"] == session.position("box"));
}

} // namespace ghoti::tests
