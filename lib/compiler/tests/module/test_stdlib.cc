#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/util>

#include "compiler/module/stdlib.hh"
#include "support/env.hh"
#include "support/path_utils.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

// Sets an environment variable for one test, putting back what it held
[[nodiscard]] auto scoped_env(const std::string& name, const std::string& value) {
    std::string previous{get_env(name).value_or("")};
    set_env(name, value);
    return gsl::finally([name, previous = std::move(previous)] { set_env(name, previous); });
}

} // namespace

TEST_CASE("Stdlib discovery via GHOTI_STDLIB env var") {
    tempfile tmp_std{"fake_std.gh"};
    {
        std::ofstream out{tmp_std.path};
        fmt::print(out, "// Fake stdlib");
    }

    const auto restore{scoped_env("GHOTI_STDLIB", tmp_std.path.string())};
    CHECK(UNWRAP(mod::find_stdlib()) == tmp_std);
    CHECK(mod::check_overrides());
}

TEST_CASE("Stdlib discovery via directory hierarchy search") {
    const auto restore{scoped_env("GHOTI_STDLIB", "")};
    const auto found{UNWRAP(mod::find_stdlib())};
    CHECK(path_utils::exists(found));
    CHECK(found.filename() == "std.gh");
}

TEST_CASE("A path override that names no file is an error, not a fallback") {
    const auto        name{GENERATE(
        std::string{"GHOTI_STDLIB"}, std::string{"GHOTI_START"}, std::string{"GHOTI_COMPILER_RT"})};
    const std::string missing{"/non_existent_stdlib_path/std.gh"};
    const auto        restore{scoped_env(name, missing)};

    const auto checked{mod::check_overrides()};
    REQUIRE_FALSE(checked);
    CHECK(checked.error().starts_with(name + " is set to '"));
    CHECK(checked.error().contains("non_existent_stdlib_path"));
    if (name == "GHOTI_STDLIB") {
        CHECK_FALSE(mod::find_stdlib());
        CHECK_FALSE(mod::find_lib_path("compiler_rt/compiler_rt.gh"));
    }
    if (name == "GHOTI_START") { CHECK_FALSE(mod::find_start()); }
}

TEST_CASE("A directory is not a file for a path override") {
    const tempdir dir{"stdlib_dir_override"};
    const auto    restore{scoped_env("GHOTI_STDLIB", dir.path.string())};
    CHECK_FALSE(mod::check_overrides());
    CHECK_FALSE(mod::find_stdlib());
}

TEST_CASE("Shipped lib resources resolve next to the stdlib") {
    const auto darwin{UNWRAP(mod::find_lib_path("libc/darwin"))};
    CHECK(path_utils::exists(darwin / "libSystem.tbd"));
    CHECK(path_utils::exists(darwin / "SDKSettings.json"));
    CHECK_FALSE(mod::find_lib_path("no_such_resource_7c1d"));
}

TEST_CASE("Quoted GHOTI_STDLIB overrides the shipped lib for std and compiler_rt") {
    const tempdir checkout{"stdlib_quoted"};
    checkout.write("lib/std/std.gh", "// Checkout stdlib");
    checkout.write("lib/compiler_rt/compiler_rt.gh", "// Checkout compiler_rt");
    const auto std_path{checkout.path / "lib" / "std" / "std.gh"};

    const auto restore{scoped_env("GHOTI_STDLIB", fmt::format("\"{}\"", std_path.string()))};

    CHECK(std::filesystem::equivalent(UNWRAP(mod::find_stdlib()), std_path));
    CHECK(std::filesystem::equivalent(UNWRAP(mod::find_lib_path("compiler_rt/compiler_rt.gh")),
                                      checkout.path / "lib" / "compiler_rt" / "compiler_rt.gh"));
}

} // namespace ghoti::tests
