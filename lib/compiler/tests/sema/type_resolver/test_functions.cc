#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/handle.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Self parameters in non-structural types") {
    helpers::expect_diagnostics(
        "const foo = fn(&self): void {};",
        sema::diagnostic{"Self parameters may only be used inside member functions",
                         sema::error::ILLEGAL_SELF_PARAMETER,
                         std::pair{0UZ, 16UZ}});
}

TEST_CASE("Module-level globals are not implicit captures") {
    helpers::expect_accepted(R"(
        const GLOBAL: i32 = 0;
        const outer = fn(): void {
            let add = fn(x: i32): i32 {
                return x + GLOBAL;
            };
        };
    )");
}

TEST_CASE("A move fn may be returned even though it mutates a captured variable") {
    helpers::expect_accepted(R"(
        const outer = fn(): auto {
            let mut n: i32 = 10;
            return move fn(): i32 {
                n = n + 5;
                return n;
            };
        };
    )");
}

TEST_CASE("A closure with only value captures may be returned without move") {
    helpers::expect_accepted(R"(
        const outer = fn(n: i32): auto {
            return fn(): i32 {
                return n;
            };
        };
    )");
}

TEST_CASE("Returning a closure received as a generic parameter is not flagged as an escape") {
    helpers::expect_accepted(R"(
        const identity = fn(x: auto): auto {
            return x;
        };

        const outer = fn(): void {
            let mut n: i32 = 10;
            let add = fn(): i32 {
                n = n + 5;
                return n;
            };
            let same = identity(add);
        };
    )");
}

TEST_CASE("Two distinct non-capturing functions with the same signature share one type") {
    helpers::expect_accepted(R"(
        const double_it = fn(x: i32): i32 {
            return x * 2;
        };
        const square_it = fn(x: i32): i32 {
            return x * x;
        };
        const fns = [2]fn(n: i32): i32{double_it, square_it};
    )");
}

TEST_CASE("Declared function arity mismatch") {
    helpers::expect_diagnostics("const foo = fn(a: i32, b: i32): void {}; const bar = foo(1);",
                                sema::diagnostic{"Expected 2 arguments, found 1",
                                                 sema::error::ARITY_MISMATCH,
                                                 std::pair{0UZ, 53UZ}});
}

TEST_CASE("Non-callable expression") {
    helpers::expect_diagnostics(
        "const bar = 5; const foo = bar();",
        sema::diagnostic{"Expression of type 'comptime_int' is not callable",
                         sema::error::NON_CALLABLE_EXPRESSION,
                         std::pair{0UZ, 27UZ}});
}

TEST_CASE("An error collected in a generic body is reported, not only its failed instantiation") {
    const auto diags{helpers::resolve_diags(R"(
        const g = fn(comptime T: type, a: T): T {
            if (a > 0) { let a = a; }
            return a;
        };
        const x = g(i32, 1);
    )")};
    CHECK(diags.message_contains("Attempt to shadow identifier 'a'"));
}

} // namespace ghoti::tests
