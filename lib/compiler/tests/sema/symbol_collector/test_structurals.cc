#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "helpers/uir.hh"

namespace ghoti::tests {

namespace {} // namespace

TEST_CASE("Shadowing member/field declarations") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {"Attempt to shadow identifier 'a'; previous declaration here: 1:7",
                sema::error::SHADOWING_DECLARATION,
                std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("const a = struct { let mut a = 2; };", expected_diag(27));
    helpers::expect_diagnostics("const a = struct { a: i32, let mut b = 2; };", expected_diag(19));
    helpers::expect_diagnostics("const a = enum {a};", expected_diag(16));
    helpers::expect_diagnostics("const a = enum {b const a = 2; };", expected_diag(24));
    helpers::expect_diagnostics("const a = union(enum) { a: i32 };", expected_diag(24));
    helpers::expect_diagnostics("const a = union(enum) { b: i32 const a = 2; };",
                                expected_diag(37));
}

} // namespace ghoti::tests
