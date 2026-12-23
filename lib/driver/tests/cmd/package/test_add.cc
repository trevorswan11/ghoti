#include <filesystem>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "codegen/llvm_scope.hh"
#include "driver/cmd/package.hh"
#include "driver/package/manifest.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Two packages side by side, `app` a program and `common-utils` a library
struct add_fixture {
    tempdir dir{"package_add"};

    add_fixture() {
        std::ostringstream said;
        REQUIRE(
            cmd::new_cmd{{.name = "app", .folder = (dir.path / "app").string()}, said}.execute());
        REQUIRE(cmd::new_cmd{
            {.name = "common-utils", .folder = (dir.path / "common").string(), .library = true},
            said}
                    .execute());
    }

    [[nodiscard]] auto manifest() const -> std::filesystem::path {
        return dir.path / "app" / "ghoti.gh";
    }

    [[nodiscard]] auto add(std::string path, std::string name, std::ostringstream& said) const
        -> bool {
        cmd::add_cmd command{
            {.path = std::move(path), .name = std::move(name), .from = (dir.path / "app").string()},
            said};
        return static_cast<bool>(command.execute());
    }
};

} // namespace

TEST_CASE("ghoti add writes a path dependency the package then builds with") {
    const codegen::llvm_scope scope;
    const add_fixture         fixture;

    std::ostringstream said;
    INFO(said.str());
    REQUIRE(fixture.add("../common", "common", said));
    CHECK(path_utils::read_file(fixture.manifest())
              .contains("    .dependencies = &.{\n        .{ .name = \"common\", .path = "
                        ".some(\"../common\") },\n    },\n"));

    fixture.dir.write("app/src/main.gh",
                      "import common;\npub const main = fn(): i32 { return common.add(2, 3); };\n");
    cmd::package_cmd run{
        {.what = cmd::packages::action::RUN, .from = (fixture.dir.path / "app").string()}, said};
    const auto ran{run.execute()};
    REQUIRE_FALSE(ran);
    CHECK(static_cast<u64>(ran.error()) == 5);
}

TEST_CASE("ghoti add names a dependency after its package unless told otherwise") {
    const add_fixture  fixture;
    std::ostringstream said;
    REQUIRE(fixture.add("../common", "", said));
    const auto manifest{UNWRAP(package::load(fixture.manifest(), said))};
    REQUIRE(manifest.dependencies.size() == 1);
    CHECK(manifest.dependencies.front().name == "common-utils");
    CHECK(manifest.dependencies.front().folder == fixture.dir.path / "common");
}

TEST_CASE("ghoti add refuses what the package couldn't build with") {
    const add_fixture fixture;
    const auto        before{path_utils::read_file(fixture.manifest())};

    std::ostringstream nowhere;
    CHECK_FALSE(fixture.add("../gone", "gone", nowhere));
    CHECK(nowhere.str().contains("No package at '../gone'"));

    // A program has nothing for another package to import
    std::ostringstream itself;
    CHECK_FALSE(fixture.add(".", "self", itself));
    CHECK(itself.str().contains("Package 'app' has no library to import"));

    std::ostringstream twice;
    REQUIRE(fixture.add("../common", "common", twice));
    const auto once{path_utils::read_file(fixture.manifest())};
    CHECK_FALSE(fixture.add("../common", "common", twice));
    CHECK(twice.str().contains("already has a dependency named 'common'"));
    CHECK(path_utils::read_file(fixture.manifest()) == once);
    CHECK(once != before);
}

} // namespace ghoti::tests
