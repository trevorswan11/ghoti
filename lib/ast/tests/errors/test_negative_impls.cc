#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "helpers/ast.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

TEST_CASE("A negative impl names an interface and a target") {
    helpers::test_parser_fail(
        "impl !Foo {}",
        syntax::diagnostic{syntax::error::NEGATIVE_IMPL_MISSING_INTERFACE, std::pair{0UZ, 5UZ}});
}

TEST_CASE("A negative impl has an empty body") {
    helpers::test_parser_fail(
        "impl !I for Foo { pub const f = fn(&self): i32 { return 1; }; }",
        syntax::diagnostic{syntax::error::NEGATIVE_IMPL_HAS_MEMBERS, std::pair{0UZ, 18UZ}});
}

} // namespace ghoti::tests
