#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/astgen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Well-placed loop control flow") {
    SECTION("For loops") {
        helpers::expect_lowers("const a = for (0..5) |i| { break; };");
        helpers::expect_lowers("const a = for (0..5) |i| { continue; };");
    }

    SECTION("Do-while loop") {
        helpers::expect_lowers("const a = do { break; } while (true);");
        helpers::expect_lowers("const a = do { continue; } while (true);");
    }

    SECTION("Infinite loop") {
        helpers::expect_lowers("const a = loop { break; };");
        helpers::expect_lowers("const a = loop { continue; };");
    }

    SECTION("While loops") {
        helpers::expect_lowers("const a = while (true) { break; };");
        helpers::expect_lowers("const a = while (true) { continue; };");
    }
}

TEST_CASE("Non-break collection shadowing") {
    helpers::expect_diagnostics(
        "const a = for (0..5) |i| { let foo = bar; } else { let mut a: i32 = undefined; }; "
        "const bar = 1;",
        sema::diagnostic{"Attempt to shadow identifier 'a'",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 59UZ}});

    helpers::expect_diagnostics(
        "const a = while (true) : (i += 1) { let foo = bar; } else { let mut a: i32 = undefined; "
        "}; const bar = 1; let mut i: i32 = 0;",
        sema::diagnostic{"Attempt to shadow identifier 'a'",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 68UZ}});
}

TEST_CASE("Shadowing in loops") {
    helpers::expect_diagnostics("const a = for (0..5) |i| { let mut a: i32 = undefined; };",
                                sema::diagnostic{"Attempt to shadow identifier 'a'",
                                                 sema::error::SHADOWING_DECLARATION,
                                                 std::pair{0UZ, 35UZ}});

    helpers::expect_diagnostics("const a = for (0..5) |i| { let mut i: i32 = undefined; };",
                                sema::diagnostic{"Redeclaration of symbol 'i'",
                                                 sema::error::IDENTIFIER_REDECLARATION,
                                                 std::pair{0UZ, 35UZ}});

    helpers::expect_diagnostics("const a = loop { let mut a: i32 = undefined; };",
                                sema::diagnostic{"Attempt to shadow identifier 'a'",
                                                 sema::error::SHADOWING_DECLARATION,
                                                 std::pair{0UZ, 25UZ}});

    helpers::expect_diagnostics("const a = while (true) { let mut a: i32 = undefined; };",
                                sema::diagnostic{"Attempt to shadow identifier 'a'",
                                                 sema::error::SHADOWING_DECLARATION,
                                                 std::pair{0UZ, 33UZ}});
}

TEST_CASE("Label redeclaration") {
    helpers::expect_diagnostics("const a = a: {};",
                                sema::diagnostic{"Attempt to shadow identifier 'a'",
                                                 sema::error::SHADOWING_DECLARATION,
                                                 std::pair{0UZ, 11UZ}});
}

TEST_CASE("Label shadowing") {
    helpers::expect_diagnostics("const a = blk: { let mut blk: i32 = undefined; };",
                                sema::diagnostic{"Attempt to shadow identifier 'blk'",
                                                 sema::error::SHADOWING_DECLARATION,
                                                 std::pair{0UZ, 25UZ}});
}

} // namespace ghoti::tests
