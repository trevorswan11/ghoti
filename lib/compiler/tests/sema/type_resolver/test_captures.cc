#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/side_tables.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A non-move closure literal returned directly cannot escape its defining frame") {
    helpers::expect_diagnostics(
        R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            return fn(): i32 {
                n = n + 5;
                return n;
            };
        };
    )",
        sema::diagnostic{"Closure captures a reference into its enclosing function and cannot be "
                         "returned directly; mark it 'move fn' to capture by value instead",
                         sema::error::ILLEGAL_CLOSURE_ESCAPE,
                         std::pair{3UZ, 19UZ}});
}

TEST_CASE("A non-move closure bound to a local first still cannot escape via that local") {
    helpers::expect_diagnostics(
        R"(
        const make_adder = fn(): auto {
            let mut n: i32 = 10;
            let g = fn(): i32 {
                n = n + 5;
                return n;
            };
            return g;
        };
    )",
        sema::diagnostic{"Closure captures a reference into its enclosing function and cannot be "
                         "returned directly; mark it 'move fn' to capture by value instead",
                         sema::error::ILLEGAL_CLOSURE_ESCAPE,
                         std::pair{7UZ, 19UZ}});
}

} // namespace ghoti::tests
