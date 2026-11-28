#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/sema.hh"
#include "helpers/uir.hh"

namespace ghoti::tests {

TEST_CASE("Label redeclaration") {
    helpers::expect_diagnostics(
        "const a = a: {};",
        sema::diagnostic{"Attempt to shadow identifier 'a'; previous declaration here: 1:7",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 11UZ}});
}

TEST_CASE("Label shadowing") {
    helpers::expect_diagnostics(
        "const a = blk: { let mut blk: i32 = undefined; };",
        sema::diagnostic{"Attempt to shadow identifier 'blk'; previous declaration here: 1:14",
                         sema::error::SHADOWING_DECLARATION,
                         std::pair{0UZ, 25UZ}});
}

} // namespace ghoti::tests
