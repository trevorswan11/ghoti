#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "driver/clap/error.hh"
#include "driver/clap/parser.hh"
#include "driver/cmd/translate_c.hh"
#include "ghoti/config.h"
#include "support/subprocess.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests {

#if GHOTI_TRANSLATE_C

namespace {

struct extra_file {
    std::string_view path;
    std::string_view source;
};

struct outcome {
    stdx::option<clap::error> error;
    std::string               printed;
};

// Reads `header`, written beside `others`, with this machine's own C library left out
[[nodiscard]] auto read_header(std::string_view        header,
                               cmd::translate::options opts   = {},
                               std::vector<extra_file> others = {}) -> outcome {
    tempdir dir{"translate_c"};
    dir.write("api.h", header);
    for (const auto& other : others) { dir.write(other.path, other.source); }
    opts.header             = dir.path / "api.h";
    opts.no_system_includes = true;
    for (auto& include_dir : opts.include_dirs) { include_dir = (dir.path / include_dir).string(); }

    std::ostringstream   printed;
    cmd::translate_c_cmd cmd{std::move(opts), printed};
    const auto           done{cmd.execute()};
    return {done ? stdx::none : stdx::option<clap::error>{done.error()}, printed.str()};
}

} // namespace

TEST_CASE("translate-c reads a header that is valid C") {
    const auto read{read_header(R"(
struct point { int x, y; };
typedef unsigned long long big;
int distance(const struct point *a, const struct point *b);
)")};
    CHECK_FALSE(read.error);
    CHECK(read.printed.empty());
}

TEST_CASE("translate-c finds the headers the compiler ships") {
    const auto read{read_header(R"(
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
size_t count(const uint8_t *bytes, bool all, va_list more);
)")};
    INFO(read.printed);
    CHECK_FALSE(read.error);
}

TEST_CASE("translate-c reports what clang says about a header, where it says it") {
    const auto read{read_header("struct point { int x; y; };\nint f(void)\n")};
    CHECK(UNWRAP(read.error) == clap::error::TRANSLATION_FAILED);
    CHECK(read.printed.contains("error[C_HEADER]: type name requires a specifier or qualifier"));
    CHECK(read.printed.contains("api.h:1:23"));
    CHECK(read.printed.contains(" 1 | struct point { int x; y; };"));
    CHECK(read.printed.contains("api.h:2:12"));
    CHECK(read.printed.contains("could not be read as C"));
    // Clang's own count of them is left out
    CHECK_FALSE(read.printed.contains("errors generated"));
}

TEST_CASE("translate-c takes include directories, macros and forced includes") {
    const std::string_view        header{R"(
#include "shape.h"
#ifndef WITH_AREA
#error "WITH_AREA is not defined"
#endif
#if LEVEL != 3
#error "LEVEL is not 3"
#endif
#ifdef DROPPED
#error "DROPPED is still defined"
#endif
shape first(before_t tag);
)"};
    const std::vector<extra_file> others{
        {.path = "inc/shape.h", .source = "typedef struct shape shape;\n"},
        {.path = "before.h", .source = "typedef int before_t;\n"},
    };

    SECTION("All given") {
        tempdir dir{"translate_c_before"};
        dir.write("before.h", others[1].source);
        const auto read{read_header(header,
                                    {.include_dirs    = {"inc"},
                                     .defines         = {"WITH_AREA", "LEVEL=3", "DROPPED"},
                                     .undefines       = {"DROPPED"},
                                     .forced_includes = {(dir.path / "before.h").string()}},
                                    others)};
        INFO(read.printed);
        CHECK_FALSE(read.error);
    }

    SECTION("None given") {
        const auto read{read_header(header, {}, others)};
        CHECK(UNWRAP(read.error) == clap::error::TRANSLATION_FAILED);
        CHECK(read.printed.contains("'shape.h' file not found"));
    }
}

TEST_CASE("translate-c hands clang the arguments after '--'") {
    const auto read{
        read_header("int f(void) { return undeclared; }\n", {.clang_args = {"-Dundeclared=1"}})};
    INFO(read.printed);
    CHECK_FALSE(read.error);
}

TEST_CASE("translate-c refuses a header that isn't there, and a target it can't read for") {
    std::ostringstream   printed;
    cmd::translate_c_cmd missing{{.header = "no_such_header_3f9a.h"}, printed};
    CHECK(UNWRAP_ERR(missing.execute()) == clap::error::FILE_NOT_FOUND);

    const auto read{read_header("int f(void);\n", {.target = std::string{"not-a-target"}})};
    CHECK(UNWRAP(read.error) == clap::error::INVALID_TARGET);
}

#endif

TEST_CASE("translate-c subcommand parser") {
    mock_argv    args{"ghoti",
                      "translate-c",
                      "api.h",
                      "-I",
                      "inc",
                      "-I",
                      "more",
                      "-D",
                      "LEVEL=3",
                      "-U",
                      "OLD",
                      "--isystem",
                      "sys",
                      "--include",
                      "before.h",
                      "--std",
                      "c11",
                      "--target",
                      "aarch64-unknown-linux-gnu",
                      "--no-system-includes",
                      "--",
                      "-Wall",
                      "-fshort-enums"};
    clap::parser parser{args.argc(), args.argv(), std::cerr, false};
    auto         cmd{UNWRAP(parser.parse())};
    const auto&  opts{UNWRAP(cmd->as_opt<cmd::translate_c_cmd>()).get_opts()};
    CHECK(opts.header == "api.h");
    CHECK(opts.include_dirs == std::vector<std::string>{"inc", "more"});
    CHECK(opts.defines == std::vector<std::string>{"LEVEL=3"});
    CHECK(opts.undefines == std::vector<std::string>{"OLD"});
    CHECK(opts.system_include_dirs == std::vector<std::string>{"sys"});
    CHECK(opts.forced_includes == std::vector<std::string>{"before.h"});
    CHECK(opts.standard == "c11");
    CHECK(UNWRAP(opts.target) == "aarch64-unknown-linux-gnu");
    CHECK(opts.no_system_includes);
    CHECK(opts.clang_args == std::vector<std::string>{"-Wall", "-fshort-enums"});
}

} // namespace ghoti::tests
