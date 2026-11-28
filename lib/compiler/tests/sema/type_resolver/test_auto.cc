#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/handle.hh"
#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Declaration auto without initializer fails") {
    helpers::expect_diagnostics("let mut a: auto = undefined;",
                                sema::diagnostic{"Type 'auto' requires an initializer expression",
                                                 sema::error::AUTO_WITHOUT_INITIALIZER,
                                                 std::pair{0UZ, 0UZ}});
}

TEST_CASE("Illegal auto usage in type aliases and function types") {
    SECTION("Type alias cannot be auto") {
        helpers::expect_diagnostics("const A = auto;",
                                    sema::diagnostic{"Type aliases cannot be 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 10UZ}});
    }

    SECTION("Function pointer type cannot have auto parameter") {
        helpers::expect_diagnostics(
            "let mut f: fn(x: auto): i32 = undefined;",
            sema::diagnostic{"Function types cannot have 'auto' parameter types",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 17UZ}});
    }

    SECTION("Function pointer type cannot have auto return type") {
        helpers::expect_diagnostics(
            "let mut f: fn(n: i32): auto = undefined;",
            sema::diagnostic{"Function types cannot have 'auto' return type",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 23UZ}});
    }

    SECTION("Array type cannot have auto element type") {
        helpers::expect_diagnostics(
            "let mut a: [5]auto = undefined;",
            sema::diagnostic{"Array elements can only have type 'auto' in a function parameter",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 14UZ}});

        helpers::expect_diagnostics(
            "let mut a: []auto = undefined;",
            sema::diagnostic{"Array elements can only have type 'auto' in a function parameter",
                             sema::error::ILLEGAL_AUTO_USAGE,
                             std::pair{0UZ, 13UZ}});
    }
}

TEST_CASE("Generic function instantiation error handling") {
    SECTION("Type error inside generic function body poisons call site") {
        helpers::expect_diagnostics(
            R"(
            const bad = fn(x: auto): auto {
                return x.non_existent_field;
            };
            const res = bad(42i32);
        )",
            sema::diagnostic{"A value of type 'i32' has no field named 'non_existent_field'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 23UZ}});
    }
}

TEST_CASE("Illegal auto usage in structural types") {
    SECTION("Struct field without default value") {
        helpers::expect_diagnostics("const S = struct { a: auto, };",
                                    sema::diagnostic{"Struct field 'a' cannot have type 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 22UZ}});
    }

    SECTION("Union field cannot have auto") {
        helpers::expect_diagnostics("const U = union(enum) { a: auto, };",
                                    sema::diagnostic{"Union field 'a' cannot have type 'auto'",
                                                     sema::error::ILLEGAL_AUTO_USAGE,
                                                     std::pair{0UZ, 27UZ}});
    }
}

} // namespace ghoti::tests
