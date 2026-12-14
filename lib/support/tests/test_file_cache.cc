#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "support/env.hh"
#include "support/file_cache.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("A project's cache folder sits at its root") {
    const tempdir dir{"file_cache_root"};
    dir.write("app/src/deep/main.gh", "");
    set_env(std::string{file_cache::LOCAL_DIR_ENV}, "");

    SECTION("Beside the folder itself with no manifest above it") {
        const auto folder{dir.path / "app" / "src" / "deep"};
        CHECK(file_cache::project_root(folder) == folder);
        CHECK(file_cache::local_dir(folder) == folder / ".ghoti-cache");
    }

    SECTION("Beside the nearest manifest above it") {
        dir.write("app/ghoti.gh", "");
        dir.write("ghoti.gh", "");
        const auto folder{dir.path / "app" / "src" / "deep"};
        CHECK(file_cache::project_root(folder) == dir.path / "app");
        CHECK(file_cache::local_dir(folder) == dir.path / "app" / ".ghoti-cache");
    }

    SECTION("Where a flag or the environment says, the flag first") {
        const auto folder{dir.path / "app"};
        set_env(std::string{file_cache::LOCAL_DIR_ENV}, (dir.path / "from_env").string());
        CHECK(file_cache::local_dir(folder) == dir.path / "from_env");
        CHECK(file_cache::local_dir(folder, dir.path / "chosen") == dir.path / "chosen");
        set_env(std::string{file_cache::LOCAL_DIR_ENV}, "");
    }
}

TEST_CASE("A prepared cache folder ignores itself") {
    const tempdir dir{"file_cache_prepare"};
    const auto    cache{dir.path / ".ghoti-cache"};
    REQUIRE(file_cache::prepare_local_dir(cache));
    CHECK(path_utils::read_file(cache / ".gitignore") == "*\n");
    // What a person wrote there since is kept
    dir.write(".ghoti-cache/.gitignore", "*\n!keep\n");
    REQUIRE(file_cache::prepare_local_dir(cache));
    CHECK(path_utils::read_file(cache / ".gitignore").contains("!keep"));
}

TEST_CASE("A cached file is current until a file it was made from changes") {
    const tempdir dir{"file_cache_stamps"};
    dir.write("a.h", "int a;");
    dir.write("b.h", "int b;");
    const auto                               cached{dir.path / "cache" / "out.gh"};
    const std::vector<std::filesystem::path> sources{dir.path / "a.h", dir.path / "b.h"};

    CHECK_FALSE(file_cache::is_current(cached));
    REQUIRE(file_cache::store_text("translated", cached, sources));
    CHECK(path_utils::read_file(cached) == "translated");
    CHECK(file_cache::is_current(cached));
    CHECK(file_cache::sources_of(cached).size() == 2);

    SECTION("An edited source") {
        dir.write("b.h", "long long b;");
        CHECK_FALSE(file_cache::is_current(cached));
    }

    SECTION("A deleted source") {
        std::filesystem::remove(dir.path / "a.h");
        CHECK_FALSE(file_cache::is_current(cached));
    }

    SECTION("Stored again over the old one") {
        dir.write("b.h", "long long b;");
        REQUIRE(file_cache::store_text("again", cached, sources));
        CHECK(path_utils::read_file(cached) == "again");
        CHECK(file_cache::is_current(cached));
    }

    SECTION("Pruned once nothing has used it for long enough") {
        file_cache::prune_unused(cached.parent_path(), std::chrono::hours{1});
        CHECK(path_utils::is_file(cached));
        file_cache::prune_unused(cached.parent_path(), std::chrono::hours{-1});
        CHECK_FALSE(path_utils::is_file(cached));
    }
}

} // namespace ghoti::tests
