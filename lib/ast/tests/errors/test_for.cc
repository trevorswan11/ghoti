#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "helpers/ast.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("Non-terminated iterables") {
    helpers::test_parser_fail(
        "for (0..4 |i| { a; } else return b;",
        syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, std::pair{0UZ, 16UZ}});
}

TEST_CASE("Missing iterables") {
    helpers::test_parser_fail(
        "for () |i| { a; } else return b;",
        syntax::diagnostic{syntax::error::FOR_MISSING_ITERABLES, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail(
        "for (", syntax::diagnostic{syntax::error::FOR_MISSING_ITERABLES, std::pair{0UZ, 0UZ}});

    helpers::test_parser_fail("for |i| { a; } else return b;",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 4});
}

TEST_CASE("Non-terminated captures") {
    helpers::test_parser_fail("for (0..4) |i { a; } else return b;",
                              syntax::diagnostic{syntax::error::UNEXPECTED_TOKEN, 0, 14});
}

TEST_CASE("Missing captures") {
    helpers::test_parser_fail(
        "for (0..4) { a; } else return b;",
        syntax::diagnostic{syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal capture") {
    helpers::test_parser_fail("for (0..4) |2| { a; } else return b;",
                              syntax::diagnostic{syntax::error::ILLEGAL_IDENTIFIER, 0, 12});
}

TEST_CASE("Iterable-capture mismatch") {
    helpers::test_parser_fail(
        "for (0..4) |i, j| { a; } else return b;",
        syntax::diagnostic{syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH, std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal for-else clause") {
    helpers::test_parser_fail("for (0..4) |i| { a; } else import std;",
                              syntax::diagnostic{syntax::error::ILLEGAL_LOOP_NON_BREAK, 0, 27});
}

TEST_CASE("A `for` loop with `.await` can't be unrolled") {
    helpers::test_parser_fail(
        "unroll for (a, b) |x, y| .await { c; }",
        syntax::diagnostic{syntax::error::FOR_ITERABLE_CAPTURE_MISMATCH, std::pair{0UZ, 7UZ}});
}

} // namespace ghoti::tests
