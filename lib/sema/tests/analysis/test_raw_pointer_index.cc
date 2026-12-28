#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("Indexing past what a raw pointer's items are offers to index what it points to") {
    const std::string_view source{GENERATE(
        "pub const f = fn(p: ^mut [2]u8): void { p[1] = 9; };\n",
        "pub const f = fn(p: ^[2]u8): u8 { return p[1]; };\n",
        "pub const f = fn(p: ^[2]u8): u8 { let x: u8 = p[1]; return x; };\n",
        "pub const f = fn(p: ^[]u8, v: u8): u8 { let mut x: u8 = v; x = p[1]; return x; };\n",
        "pub const f = fn(p: ^mut []mut u8, v: u8): void { p[1] = v; };\n",
        "const g = fn(v: u8): u8 { return v; };\n"
        "pub const f = fn(p: ^[2]u8): u8 { return g(p[1]); };\n")};
    CAPTURE(source);
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    REQUIRE(found.errors.begin()->get_fixes().size() == 1);
    const auto fixed{helpers::edited(source, found.errors.begin()->get_fixes()[0].edits)};
    CHECK(fixed.contains("(*p)[1]"));
    helpers::expect_accepted(fixed);
}

TEST_CASE("A mismatch that indexing through would not mend gets no such fix") {
    const auto code_of{[](std::string_view source) {
        mod::memory_loader loader;
        loader.add(helpers::TEST_FILENAME, std::string{source});
        const auto found{
            helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors.begin()->get_fixes().empty());
        return found.errors.begin()->get_error();
    }};
    CHECK(code_of("pub const f = fn(p: ^[2]u8): bool { let x: bool = p[1]; return x; };\n") ==
          error::TYPE_MISMATCH);
    CHECK(code_of("pub const f = fn(p: ^u8): bool { let x: bool = p[1]; return x; };\n") ==
          error::TYPE_MISMATCH);
}

TEST_CASE("The rewrite to `(*p)[i]` covers the whole pointer expression") {
    const auto [written, wanted]{
        GENERATE(table<std::string_view, std::string_view>({{"s.p[1]", "(*s.p)[1]"},
                                                            {"p[0][1]", "(*p[0])[1]"},
                                                            {"id(q)[1]", "(*id(q))[1]"},
                                                            {"(q + 1)[0]", "(*(q + 1))[0]"}}))};
    CAPTURE(written);
    const auto source{
        fmt::format("const S = struct {{ p: ^[2]u8 }};\n"
                    "const id = fn(p: ^[2]u8): ^[2]u8 {{ return p; }};\n"
                    "pub const f = fn(s: S, p: ^^[2]u8, q: ^[2]u8): u8 {{\n    _ = s; _ = p; _ = "
                    "id(q);\n    return {};\n}};\n",
                    written)};
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, source);
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    REQUIRE(found.errors.begin()->get_fixes().size() == 1);
    const auto fixed{helpers::edited(source, found.errors.begin()->get_fixes()[0].edits)};
    CHECK(fixed.contains(fmt::format("return {};", wanted)));
    helpers::expect_accepted(fixed);
}

} // namespace ghoti::tests
