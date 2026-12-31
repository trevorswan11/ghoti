#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

const std::vector<helpers::mock_file> LIB{
    {"lib.gh", R"(
        pub import "inner.gh" as inner;
        pub import "inner.gh" as .{ .|DEPTH|, .Mode = |Switch| };
        pub const Item = struct { pub v: i32 };
        pub const twice = fn(n: i32): i32 { return n * 2; };
        const hidden = 3;
    )"},
    {"inner.gh", R"(
        import "inner.gh" as .{ .Mode = |Own| };
        pub const DEPTH = 7;
        pub const Mode = enum { on, off };
        pub const start = fn(): Own { return .off; };
    )"},
};

} // namespace

TEST_CASE("An import takes names out of its module (#1749)") {
    CHECK(helpers::compile_and_run(R"(
        import "lib.gh" as .{ .|Item|, .twice = |double|, .inner = .{ .|start| }, .|DEPTH|, .|Switch| };
        pub const main = fn(): i32 {
            let it: Item = .{ .v = double(4) };
            let s: Switch = start();
            return it.v * 10 + DEPTH + @intFromBool(i32, s == .off);
        };
    )",
                                   LIB) == 88);
}

TEST_CASE("An import in a function or a test takes names too") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            import "lib.gh" as .{ .|twice|, .inner = .{ .|DEPTH| } };
            return twice(DEPTH);
        };
    )",
                                   LIB) == 14);
    const std::string_view wanted{GENERATE("14", "15")};
    CAPTURE(wanted);
    CHECK((helpers::compile_and_run_tests(fmt::format(R"(
        test "names" {{
            import "lib.gh" as .{{ .|twice|, .inner = .{{ .|DEPTH| }} }};
            if (twice(DEPTH) != {}) {{ @trap(); }}
        }}
    )",
                                                      wanted),
                                          LIB) == 0) == (wanted == "14"));
}

TEST_CASE("The names of an import in a function are there when it is") {
    const std::string_view gate{GENERATE("@[cfg(ptr_bits == 8)]", "@[testing]")};
    CAPTURE(gate);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const twice = fn(n: i32): i32 {{ return n * 3; }};
        pub const main = fn(): i32 {{
            {} import "lib.gh" as .{{ .|DEPTH| }};
            return twice(1);
        }};
    )",
                                               gate),
                                   LIB) == 3);
}

TEST_CASE("An import that takes names gives the module none") {
    const auto found{helpers::resolver_error_codes(
        "import \"lib.gh\" as .{ .|twice| }; pub const main = fn(): i32 { return lib.twice(1); };",
        LIB)};
    CHECK(found == std::vector<sema::error>{sema::error::UNDECLARED_IDENTIFIER});
}

TEST_CASE("The names of an import are there when it is") {
    const std::string_view gate{GENERATE("@[cfg(ptr_bits == 8)]", "@[testing]")};
    CAPTURE(gate);
    CHECK(helpers::compile_and_run(fmt::format("{} import \"lib.gh\" as .{{ .|twice| }};"
                                               "const twice = fn(n: i32): i32 {{ return n * 3; }};"
                                               "pub const main = fn(): i32 {{ return twice(1); }};",
                                               gate),
                                   LIB) == 3);
}

TEST_CASE("A name an import can't take is reported once") {
    const auto [pattern, code]{GENERATE(table<std::string_view, sema::error>({
        {".{ .|nope| }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ .|hidden| }", sema::error::ILLEGAL_PRIVATE_ACCESS},
        {".{ .inner = .{ .|nope| } }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ |Item| }", sema::error::ILLEGAL_MATCH_PATTERN},
        {".{ .|main| }", sema::error::UNDECLARED_IDENTIFIER},
    }))};
    CAPTURE(pattern);
    const auto found{helpers::resolver_error_codes(
        fmt::format("import \"lib.gh\" as {}; pub const run = fn(): i32 {{ return 0; }};", pattern),
        LIB)};
    CHECK(found == std::vector<sema::error>{code});
}

TEST_CASE("An error about an import's names calls the module what was imported") {
    const std::string  source{"import \"other.gh\" as .{ .|nope| };\n"
                              "pub const main = fn(): i32 { return 0; };\n"};
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, source);
    loader.add("other.gh", "pub const a = 1;");
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_message()->contains("'other.gh'"));
    CHECK_FALSE(found.errors[0].get_message()->contains("__ghoti"));
}

} // namespace ghoti::tests
