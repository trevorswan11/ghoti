#include <fstream>
#include <ios>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/module/error.hh"
#include "compiler/module/file_loader.hh"
#include "ghoti/config.h"
#include "helpers/common.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

constexpr std::string_view expected_contents{"This is ghoti-ful\n"};

TEST_CASE("Reading file off of disk correctly") {
    mod::file_loader loader;
    const auto       normalized{UNWRAP(loader.normalize("lib/compiler/tests/module/mock.inc"))};

    const auto contents{UNWRAP(loader.load(normalized))};
    CHECK(contents.size() == expected_contents.size());
    CHECK(contents == expected_contents);
}

TEST_CASE("A file is read whole, with Windows line endings read as the platform's text mode does") {
    const tempdir dir{"file_loader_crlf"};
    const auto    path{dir.path / "crlf.gh"};
    {
        std::ofstream out{path, std::ios::binary};
        out << "const a = 1;\r\nconst b = \"\r\";\r\n";
    }

    mod::file_loader loader;
    const auto       contents{UNWRAP(loader.load(UNWRAP(loader.normalize(path))))};
#if GHOTI_WINDOWS
    CHECK(contents == "const a = 1;\nconst b = \"\r\";\n");
#else
    CHECK(contents == "const a = 1;\r\nconst b = \"\r\";\r\n");
#endif
}

TEST_CASE("Path load on file not on disk") {
    mod::file_loader loader;
    const auto       normalized{UNWRAP(loader.normalize("lib/compiler/tests/module/mock"))};
    const auto       actual{UNWRAP_ERR(loader.load(normalized))};

    const mod::diagnostic expected{fmt::format("Path '{}' does not exist", normalized.string()),
                                   mod::error::PATH_DOES_NOT_EXIST};
    CHECK(actual == expected);
}

TEST_CASE("Path load on directory on disk") {
    mod::file_loader loader;
    const auto       normalized{UNWRAP(loader.normalize("lib/compiler/tests/module"))};
    const auto       actual{UNWRAP_ERR(loader.load(normalized))};

    const mod::diagnostic expected{fmt::format("Path '{}' is not a file", normalized.string()),
                                   mod::error::PATH_IS_NOT_FILE};
    CHECK(actual == expected);
}

} // namespace ghoti::tests
