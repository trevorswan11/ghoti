#include <array>
#include <filesystem>
#include <iterator>
#include <sstream>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ghoti/config.h"
#include "helpers/common.hh"
#include "module/error.hh"
#include "module/file_loader.hh"
#include "module/memory_loader.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

TEST_CASE("Fetching absolute file modules") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};

#if GHOTI_WINDOWS
    const std::filesystem::path root{"C:/fake"};
    const std::filesystem::path elsewhere{"D:/other"};
#else
    const std::filesystem::path root{"/fake"};
    const std::filesystem::path elsewhere{"/other"};
#endif
    loader.add(root / "lib" / "foo.gh", "pub const x = 1;");

    // An absolute import ignores its importer's directory and dedupes with the relative spelling
    const auto absolute{UNWRAP(manager.try_get_file_module(root / "lib" / "foo.gh", elsewhere))};
    const auto relative{UNWRAP(manager.try_get_file_module("lib/foo.gh", root))};
    CHECK(absolute.get() == relative.get());

    const auto missing{UNWRAP_ERR(manager.try_get_file_module(root / "missing.gh", elsewhere))};
    CHECK(missing.get_error() == mod::error::PATH_DOES_NOT_EXIST);
}

TEST_CASE("Looking up a module that isn't loaded finds none, with no builtin or start module") {
    mod::memory_loader        loader;
    const mod::module_manager manager{loader};
    CHECK_FALSE(manager.has_builtin_module());
    CHECK_FALSE(manager.find_loaded("never_loaded.gh"));
}

TEST_CASE("Fetching missing library modules") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    const auto          actual{UNWRAP_ERR(manager.try_get_library_module("foo"))};

    const mod::diagnostic expected{
        "Unknown module 'foo': there is no library of that name, and no 'foo/mod.gh' beside the "
        "importing file",
        mod::error::MODULE_DOES_NOT_EXIST,
    };
    CHECK(actual == expected);
}

TEST_CASE("Adding duplicate library module") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    REQUIRE(manager.add_library_module("foo", "foo.gh"));
    const auto actual{UNWRAP_ERR(manager.add_library_module("foo", "src/foo.gh"))};

    const mod::diagnostic expected{
        "Attempt to add duplicate module 'foo' from path 'src/foo.gh' which already exists at "
        "path 'foo.gh'",
        mod::error::MODULE_ALREADY_EXISTS,
    };
    CHECK(actual == expected);
}

namespace {

#if GHOTI_WINDOWS
const std::filesystem::path FAKE_ROOT{"C:/fake"};
#else
const std::filesystem::path FAKE_ROOT{"/fake"};
#endif

[[nodiscard]] auto count_of(std::string_view text, std::string_view needle) -> usize {
    usize count{0};
    for (auto at{text.find(needle)}; at != std::string_view::npos;
         at = text.find(needle, at + needle.size())) {
        count += 1;
    }
    return count;
}

} // namespace

TEST_CASE("`import name;` finds a library, then the folder beside the importing file") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "geo" / "mod.gh", "pub const a = 1;");
    loader.add(FAKE_ROOT / "lib" / "geo.gh", "pub const a = 2;");
    loader.add(FAKE_ROOT / "geo" / "deep" / "mod.gh", "pub const a = 3;");

    const auto folder{UNWRAP(manager.try_get_library_module("geo", FAKE_ROOT))};
    CHECK(folder->path == (FAKE_ROOT / "geo" / "mod.gh").lexically_normal());
    CHECK(manager.find_loaded_library_module("geo", FAKE_ROOT).get() == folder.get());
    CHECK_FALSE(manager.hidden_module("geo", FAKE_ROOT));

    // Only beside the file that asks
    CHECK(UNWRAP(manager.try_get_library_module("deep", FAKE_ROOT / "geo"))->path ==
          (FAKE_ROOT / "geo" / "deep" / "mod.gh").lexically_normal());
    CHECK(UNWRAP_ERR(manager.try_get_library_module("deep", FAKE_ROOT)).get_error() ==
          mod::error::MODULE_DOES_NOT_EXIST);

    REQUIRE(manager.add_library_module("geo", FAKE_ROOT / "lib" / "geo.gh"));
    CHECK(UNWRAP(manager.try_get_library_module("geo", FAKE_ROOT))->path ==
          (FAKE_ROOT / "lib" / "geo.gh").lexically_normal());
    CHECK(UNWRAP(manager.hidden_module("geo", FAKE_ROOT)) == folder->path);
}

TEST_CASE("`import package;` finds the root of the package or library a file is in") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    const auto at{[](std::string_view path) { return (FAKE_ROOT / path).lexically_normal(); }};
    for (const auto* path : {"app/lib.gh",
                             "app/geo/deep/one.gh",
                             "app/vendor/tide/root.gh",
                             "app/vendor/tide/in/one.gh",
                             "cache/out/made.gh",
                             "tools/a.gh",
                             "tools/in/one.gh",
                             "pair/a.gh",
                             "pair/b.gh",
                             "loose/one.gh",
                             "loose/package/mod.gh"}) {
        loader.add(at(path), "");
    }
    manager.set_packages({{.name      = "app",
                           .root      = at("app"),
                           .imports   = {},
                           .features  = {},
                           .root_file = at("app/lib.gh"),
                           .folders   = {at("cache/out")}},
                          {.name      = "tide",
                           .root      = at("app/vendor/tide"),
                           .imports   = {},
                           .features  = {},
                           .root_file = at("app/vendor/tide/root.gh")}});
    REQUIRE(manager.add_library_module("tools", at("tools/a.gh")));
    REQUIRE(manager.add_library_module("a", at("pair/a.gh")));
    REQUIRE(manager.add_library_module("b", at("pair/b.gh")));

    const auto root_from{[&](std::string_view folder) {
        return UNWRAP(manager.try_get_library_module("package", at(folder)))->path;
    }};
    CHECK(root_from("app") == at("app/lib.gh"));
    CHECK(root_from("app/geo/deep") == at("app/lib.gh"));
    CHECK(root_from("app/vendor/tide/in") == at("app/vendor/tide/root.gh"));
    CHECK(root_from("cache/out") == at("app/lib.gh"));
    CHECK(root_from("tools/in") == at("tools/a.gh"));
    CHECK(UNWRAP(manager.find_loaded_library_module("package", at("app/geo"))).path ==
          at("app/lib.gh"));

    const auto refused{[&](std::string_view folder) {
        const auto err{UNWRAP_ERR(manager.try_get_library_module("package", at(folder)))};
        CHECK(err.get_error() == mod::error::NO_PACKAGE_ROOT);
        return std::string{UNWRAP(err.get_message())};
    }};
    CHECK(refused("pair").contains("Several libraries"));
    const auto loose{refused("loose")};
    CHECK(loose.contains("ghoti.gh"));
    CHECK(loose.contains("\"package/mod.gh\""));
    CHECK_FALSE(manager.hidden_module("package", at("loose")));

    // One that is a `mod.gh` is the folder's root, whichever was given first
    loader.add(at("pair/mod.gh"), "");
    REQUIRE(manager.add_library_module("c", at("pair/mod.gh")));
    CHECK(root_from("pair") == at("pair/mod.gh"));

    CHECK(UNWRAP_ERR(manager.add_library_module("package", at("tools/a.gh"))).get_error() ==
          mod::error::RESERVED_MODULE_NAME);
}

TEST_CASE("std's own folders are found before a program's library of the same name") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "std" / "mod.gh", "pub import mem;");
    loader.add(FAKE_ROOT / "std" / "mem" / "mod.gh", "");
    loader.add(FAKE_ROOT / "app" / "mem.gh", "");
    REQUIRE(manager.add_library_module("std", FAKE_ROOT / "std" / "mod.gh"));
    REQUIRE(manager.add_library_module("mem", FAKE_ROOT / "app" / "mem.gh"));

    const auto in_std{UNWRAP(manager.try_get_library_module("mem", FAKE_ROOT / "std"))};
    CHECK(in_std->path == (FAKE_ROOT / "std" / "mem" / "mod.gh").lexically_normal());
    CHECK(manager.find_loaded_library_module("mem", FAKE_ROOT / "std").get() == in_std.get());
    CHECK_FALSE(manager.hidden_module("mem", FAKE_ROOT / "std"));
    CHECK(UNWRAP(manager.try_get_library_module("mem", FAKE_ROOT / "app"))->path ==
          (FAKE_ROOT / "app" / "mem.gh").lexically_normal());
    CHECK(UNWRAP(manager.try_get_library_module("std", FAKE_ROOT / "std"))->path ==
          (FAKE_ROOT / "std" / "mod.gh").lexically_normal());
}

TEST_CASE("Diagnostics print sorted by module path whatever the load order") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "b.gh", "const x = else;\n");
    loader.add(FAKE_ROOT / "a.gh", "const y = else;\n");
    DISCARD(UNWRAP(manager.try_get_file_module(FAKE_ROOT / "b.gh")));
    DISCARD(UNWRAP(manager.try_get_file_module(FAKE_ROOT / "a.gh")));

    std::ostringstream os;
    manager.print_all_diagnostics(os);
    const auto printed{os.view()};
    const auto a_at{printed.find("a.gh:1:11")};
    const auto b_at{printed.find("b.gh:1:11")};
    REQUIRE(a_at != std::string_view::npos);
    REQUIRE(b_at != std::string_view::npos);
    CHECK(a_at < b_at);
}

TEST_CASE("A module's diagnostics print sorted by position") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "c.gh", "const a = 1;\nconst b = 2;\n");
    const auto module{UNWRAP(manager.try_get_file_module(FAKE_ROOT / "c.gh"))};

    sema::diagnostics list;
    list.emplace_back("second", sema::error::TYPE_MISMATCH, source_location{1, 0});
    list.emplace_back("first", sema::error::TYPE_MISMATCH, source_location{0, 0});
    module->error_out(std::move(list), mod::module_state::POISONED);

    std::ostringstream os;
    module->print_diagnostics(os);
    const auto printed{os.view()};
    CHECK(printed.find("first") < printed.find("second"));
}

TEST_CASE("The error limit stops printing and counts the rest") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "d.gh", "const x = else;\nconst y = else;\nconst z = else;\n");
    DISCARD(UNWRAP(manager.try_get_file_module(FAKE_ROOT / "d.gh")));

    manager.set_error_limit(2);
    std::ostringstream os;
    manager.print_all_diagnostics(os);
    CHECK(count_of(os.view(), "error[") == 2);
    CHECK(os.view().contains("d.gh:2:11"));
    CHECK_FALSE(os.view().contains("d.gh:3:11"));
    CHECK(os.view().ends_with("1 more error not shown\n"));
}

TEST_CASE("Without an error limit every error prints") {
    mod::memory_loader  loader;
    mod::module_manager manager{loader};
    loader.add(FAKE_ROOT / "e.gh", "const x = else;\nconst y = else;\nconst z = else;\n");
    DISCARD(UNWRAP(manager.try_get_file_module(FAKE_ROOT / "e.gh")));

    std::ostringstream os;
    manager.print_all_diagnostics(os);
    CHECK(count_of(os.view(), "error[") == 3);
    CHECK_FALSE(os.view().contains("not shown"));
}

TEST_CASE("A layered manager finds its parent's modules and loads only what the parent lacks") {
#if GHOTI_WINDOWS
    const std::filesystem::path root{"C:/fake"};
#else
    const std::filesystem::path root{"/fake"};
#endif
    mod::memory_loader loader;
    loader.add(root / "lib" / "lib.gh", "pub const x = 1;");
    loader.add(root / "shared.gh", "pub const y = 2;");
    loader.add(root / "app.gh", "pub const z = 3;");

    mod::module_manager base{loader};
    REQUIRE(base.add_library_module("lib", root / "lib" / "lib.gh"));
    const auto  lib{UNWRAP(base.try_get_library_module("lib"))};
    const auto  shared{UNWRAP(base.try_get_file_module(root / "shared.gh"))};
    const auto& builtin{base.get_or_create_builtin_module("pub const b = 0;")};

    mod::module_manager layer{loader, base};
    // By name, by path and through an importer's directory, the parent's module is the one found
    CHECK(UNWRAP(layer.try_get_library_module("lib")).get() == lib.get());
    CHECK(UNWRAP(layer.find_loaded_library_module("lib")).path == lib->path);
    CHECK(UNWRAP(layer.try_get_file_module("shared.gh", root)).get() == shared.get());
    CHECK(&UNWRAP(layer.find_file_module(root / "shared.gh")) == shared.get());
    CHECK(&UNWRAP(std::as_const(layer).find_loaded(root / "shared.gh")) == shared.get());
    CHECK(layer.has_builtin_module());
    CHECK(&layer.builtin_module() == &builtin);
    CHECK(&layer.get_or_create_builtin_module("pub const other = 1;") == &builtin);
    CHECK(layer.begin() == layer.end());
    CHECK_FALSE(layer.owns(*shared));
    CHECK(base.owns(*shared));
    CHECK(base.owns(builtin));

    // Registering the parent's library again is fine, and at another path it is a duplicate
    CHECK(layer.add_library_module("lib", root / "lib" / "lib.gh"));
    CHECK(UNWRAP_ERR(layer.add_library_module("lib", root / "app.gh")).get_error() ==
          mod::error::MODULE_ALREADY_EXISTS);

    // A file the parent never loaded is the layer's own, and the parent doesn't learn of it
    const auto app{UNWRAP(layer.try_get_file_module(root / "app.gh"))};
    CHECK(layer.owns(*app));
    CHECK_FALSE(base.find_file_module(root / "app.gh"));
    CHECK(std::distance(layer.begin(), layer.end()) == 1);
}

TEST_CASE("Parsing ahead leaves every reachable file parsed for the load that asks for it") {
    const tempdir dir{"parse_ahead"};
    dir.write("main.gh",
              "import \"a.gh\" as a;\n"
              "import \"sub/b.gh\" as b;\n"
              "pub const x = a.x + b.y;\n");
    dir.write("a.gh", "import \"sub/b.gh\" as b;\npub const x = b.y;\n");
    dir.write("sub/b.gh", "pub const y = 1;\n");

    mod::file_loader    loader;
    mod::module_manager manager{loader};
    const std::array    roots{dir.path / "main.gh"};
    manager.parse_ahead(roots);

    // With the files gone, only what was parsed ahead can answer
    std::filesystem::remove(dir.path / "a.gh");
    std::filesystem::remove(dir.path / "sub" / "b.gh");
    const auto main{UNWRAP(manager.try_get_file_module(dir.path / "main.gh"))};
    const auto a{UNWRAP(manager.try_get_file_module("a.gh", main->parent_path))};
    const auto b{UNWRAP(manager.try_get_file_module("sub/b.gh", main->parent_path))};
    CHECK(main->is_ok());
    CHECK(a->is_ok());
    CHECK(std::string_view{b->source} == "pub const y = 1;\n");
    // and a second import of a file finds the same module
    CHECK(UNWRAP(manager.try_get_file_module("sub/b.gh", a->parent_path)).get() == b.get());
}

TEST_CASE("Parsing ahead goes by the names of the package each file is in") {
    const tempdir dir{"parse_ahead_packages"};
    dir.write("app/lib.gh", "import dep;\nimport in;\n");
    dir.write("app/in/mod.gh", "");
    dir.write("app/deep/one.gh", "import package;\n");
    dir.write("tide/lib.gh", "import dep;\n");
    dir.write("first.gh", "pub const n = 1;\n");

    mod::file_loader    loader;
    mod::module_manager manager{loader};
    manager.set_packages(
        {{.name      = "app",
          .root      = dir.path / "app",
          .imports   = {{"dep", dir.path / "tide" / "lib.gh"}},
          .root_file = dir.path / "app" / "lib.gh"},
         {.name = "tide", .root = dir.path / "tide", .imports = {{"dep", dir.path / "first.gh"}}}});
    const std::array roots{dir.path / "app" / "deep" / "one.gh"};
    manager.parse_ahead(roots);

    for (const auto* file : {"app/lib.gh", "app/in/mod.gh", "tide/lib.gh", "first.gh"}) {
        std::filesystem::remove(dir.path / file);
    }
    const auto one{UNWRAP(manager.try_get_file_module(roots.front()))};
    const auto root{UNWRAP(manager.try_get_library_module("package", one->parent_path))};
    CHECK(root->path.filename() == "lib.gh");
    const auto tide{UNWRAP(manager.try_get_library_module("dep", root->parent_path))};
    CHECK(tide->path.parent_path().filename() == "tide");
    const auto first{UNWRAP(manager.try_get_library_module("dep", tide->parent_path))};
    CHECK(std::string_view{first->source} == "pub const n = 1;\n");
}

TEST_CASE("Parsing ahead reports nothing itself") {
    const tempdir dir{"parse_ahead_errors"};
    dir.write("main.gh",
              "import \"broken.gh\" as broken;\n"
              "import \"missing.gh\" as missing;\n"
              "pub const x = 1;\n");
    dir.write("broken.gh", "pub const = ;\n");

    mod::file_loader    loader;
    mod::module_manager manager{loader};
    const std::array    roots{dir.path / "main.gh", dir.path / "nowhere.gh"};
    manager.parse_ahead(roots);

    // A file with a syntax error is the errored module a plain load makes of it
    const auto          main{UNWRAP(manager.try_get_file_module(dir.path / "main.gh"))};
    const auto          broken{UNWRAP(manager.try_get_file_module("broken.gh", main->parent_path))};
    mod::file_loader    plain_loader;
    mod::module_manager plain{plain_loader};
    const auto          expected{UNWRAP(plain.try_get_file_module(dir.path / "broken.gh"))};
    CHECK(broken->is_errored());
    CHECK(broken->parse_diagnostics.size() == expected->parse_diagnostics.size());

    // and a file that isn't there fails at the load that names it
    const auto missing{UNWRAP_ERR(manager.try_get_file_module("missing.gh", main->parent_path))};
    CHECK(missing.get_error() == mod::error::PATH_DOES_NOT_EXIST);
}

} // namespace ghoti::tests
