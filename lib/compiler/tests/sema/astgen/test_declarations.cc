#include <array>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "compiler/syntax/builtins.hh"
#include "helpers/astgen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using helpers::mock_file;

TEST_CASE("Discard statement collection") {
    helpers::expect_lowers("_ = 0..20;");
    helpers::expect_lowers("const a = fn(&self, comptime c: type): void { _ = c; };");
}

TEST_CASE("Duplicate identifiers") {
    helpers::expect_diagnostics("const a = 2; import a;",
                                helpers::make_vector<mock_file>(mock_file{
                                    .path = "a.gh", .source = "const foo = 1;", .name = "a"}),
                                sema::diagnostic{"Redeclaration of symbol 'a'",
                                                 sema::error::IDENTIFIER_REDECLARATION,
                                                 std::pair{0UZ, 13UZ}});
}

TEST_CASE("Semantically illegal statements") {
    helpers::expect_diagnostics("{}",
                                sema::diagnostic{"Cannot have block at the top level",
                                                 sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
                                                 std::pair{0UZ, 0UZ}});

    helpers::expect_diagnostics("defer 2;",
                                sema::diagnostic{"Cannot have defer outside of a function's scope",
                                                 sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
                                                 std::pair{0UZ, 0UZ}});

    helpers::expect_diagnostics("return 2;",
                                sema::diagnostic{"Cannot return outside of a function",
                                                 sema::error::ILLEGAL_CONTROL_FLOW,
                                                 std::pair{0UZ, 0UZ}});

    helpers::expect_diagnostics("break; continue;",
                                sema::diagnostic{"Cannot break outside of a loop or label",
                                                 sema::error::ILLEGAL_CONTROL_FLOW,
                                                 std::pair{0UZ, 0UZ}},
                                sema::diagnostic{"Cannot continue outside of a loop",
                                                 sema::error::ILLEGAL_CONTROL_FLOW,
                                                 std::pair{0UZ, 7UZ}});
}

using namespace std::string_view_literals;

constexpr std::array RESTRICTED_INPUTS{
    std::pair{"a = struct { let mut b = 2; };"sv, "struct"sv},
    std::pair{"a = enum { A };"sv, "enum"sv},
    std::pair{"a = union(enum) { b: bool };"sv, "union"sv},
};

TEST_CASE("Restricted non-const top level declarations") {
    for (const auto& [input, desc] : RESTRICTED_INPUTS) {
        for (const auto binding : {"let"sv, "let mut"sv}) {
            helpers::expect_diagnostics(
                fmt::format("{} {}", binding, input),
                sema::diagnostic{fmt::format("All {}s must be declared with 'const'", desc),
                                 sema::error::ILLEGAL_NON_CONST_STATEMENT,
                                 std::pair{0UZ, 0UZ}});
        }
    }
}

TEST_CASE("Restricted non-const member types") {
    for (const auto& [input, desc] : RESTRICTED_INPUTS) {
        helpers::expect_diagnostics(
            fmt::format("const S = struct {{ let mut {} }};", input),
            sema::diagnostic{fmt::format("All {}s must be declared with 'const'", desc),
                             sema::error::ILLEGAL_NON_CONST_STATEMENT,
                             std::pair{0UZ, 19UZ}});
    }
}

} // namespace ghoti::tests
