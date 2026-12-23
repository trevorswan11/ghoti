#include <filesystem>
#include <sstream>
#include <string>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "codegen/llvm_scope.hh"
#include "driver/cmd/package.hh"
#include "driver/package/manifest.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("ghoti new writes a package that builds and passes its own test") {
    const codegen::llvm_scope scope;
    const tempdir             dir{"package_new"};
    const bool                library{GENERATE(false, true)};
    CAPTURE(library);
    const auto folder{dir.path / "tidepool"};

    std::ostringstream said;
    cmd::new_cmd made{{.name = "tidepool", .folder = folder.string(), .library = library}, said};
    INFO(said.str());
    REQUIRE(made.execute());
    CHECK(path_utils::read_file(folder / ".gitignore") == "ghoti-out/\n.ghoti-cache/\n");

    const auto manifest{UNWRAP(package::load(folder / "ghoti.gh", said))};
    CHECK(manifest.name == "tidepool");
    REQUIRE(manifest.artifacts.size() == 1);
    CHECK(manifest.artifacts.front().kind ==
          (library ? package::artifact_kind::STATIC_LIB : package::artifact_kind::EXE));

    cmd::package_cmd build{{.from = folder.string()}, said};
    CHECK(build.execute());
    cmd::package_cmd test{{.what = cmd::packages::action::TEST, .from = folder.string()}, said};
    CHECK(test.execute());
}

TEST_CASE("ghoti new leaves what is already there alone") {
    const tempdir dir{"package_new_existing"};
    dir.write("src/main.gh", "pub const main = fn(): i32 { return 4; };\n");
    dir.write(".gitignore", "build/\n");

    std::ostringstream said;
    cmd::new_cmd       made{{.name = "kept", .folder = dir.path.string()}, said};
    REQUIRE(made.execute());
    CHECK(path_utils::read_file(dir.path / "src" / "main.gh").contains("return 4"));
    CHECK(path_utils::read_file(dir.path / ".gitignore").contains("build/"));

    // A folder that already holds a package is refused, as is a name that can't be one
    cmd::new_cmd again{{.name = "kept", .folder = dir.path.string()}, said};
    CHECK_FALSE(again.execute());
    CHECK(said.str().contains("already holds a package"));
    cmd::new_cmd spaced{{.name = "two words", .folder = (dir.path / "other").string()}, said};
    CHECK_FALSE(spaced.execute());
    CHECK(said.str().contains("can't name a package"));
}

} // namespace ghoti::tests
