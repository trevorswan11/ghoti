#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/memory.hh>
#include <stdx/option.hh>

#include "compiler/module/overlay_loader.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/navigation.hh"
#include "driver/cmd/lsp/session.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view HEADER{
    "typedef struct Point { int x; int y; } Point;\nint span(const Point* a, const Point* b);\n"};

constexpr std::string_view MAIN{"import c \"point.h\" as c;\n"
                                "pub const reach = fn(a: ^c.Point, b: ^c.Point): c_int {\n"
                                "    return c.span(a, b);\n"
                                "};\n"};

// A session over a file on disk that imports the header beside it
struct c_import_fixture {
    tempdir                          dir{"lsp_import_c"};
    mod::overlay_loader              loader;
    lsp::analysis_config             config;
    stdx::box<lsp::analysis_session> session;

    c_import_fixture()
        : config{.c_headers = {.no_system_includes = true}, .cache_dir = dir.path / ".ghoti-cache"},
          session{[&] {
              dir.write("point.h", HEADER);
              dir.write("main.gh", MAIN);
              return stdx::make_box<lsp::analysis_session>(loader, std::cerr, stdx::none, config);
          }()} {}
};

} // namespace

TEST_CASE("The editor reads a C header import as a build does") {
    c_import_fixture fixture;
    const auto       module{UNWRAP(fixture.session->analyze(fixture.dir.path / "main.gh"))};
    INFO(module->printable_diagnostics().size());
    CHECK(module->is_ok());

    const auto& manager{fixture.session->get_manager()};
    const auto  cache{fixture.dir.path / ".ghoti-cache" / "c"};

    // The path and a name the header declares both lead into its translation
    const auto from_path{UNWRAP(lsp::definition_target_at(manager, *module, {0, 12}))};
    CHECK(from_path.name.path.parent_path().filename() == cache.filename());
    CHECK(from_path.name.path.filename().string().starts_with("point-"));
    const auto from_member{UNWRAP(lsp::definition_target_at(manager, *module, {2, 14}))};
    CHECK(from_member.name.path == from_path.name.path);

    const auto links{lsp::import_links(manager, *module)};
    REQUIRE(links.size() == 1);
    CHECK(links.front().target == from_path.name.path);
}

TEST_CASE("A C header the editor can't read is an error on the import") {
    c_import_fixture fixture;
    fixture.dir.write("point.h", "typedef struct { missing_t x; } Point;\n");
    const auto module{UNWRAP(fixture.session->analyze(fixture.dir.path / "main.gh"))};
    CHECK_FALSE(module->is_ok());
}

} // namespace ghoti::tests
