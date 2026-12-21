#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Operator type checking") {
    SECTION("Valid binary arithmetic succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(a: i32, b: i32): i32 {
                return a + b;
            };
        )");
    }

    SECTION("Adding booleans fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: bool, b: bool): void {
                let x = a + b;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{2UZ, 24UZ}});
    }

    SECTION("Mismatched numeric types in addition without cast fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32, b: f32): void {
                let x = a + b;
            };
        )",
            sema::diagnostic{sema::error::NO_PEER_TYPE, std::pair{2UZ, 24UZ}});
    }

    SECTION("Comparing two differently-typed integer variables still fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32, b: usize): void {
                _ = a < b;
            };
        )",
            sema::diagnostic{sema::error::NO_PEER_TYPE, std::pair{2UZ, 20UZ}});
    }

    SECTION("Logical negation on non-boolean fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: i32): void {
                let x = !a;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{2UZ, 24UZ}});
    }

    SECTION("Unary negation on unsigned integer fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: u32): void {
                let x = -a;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{2UZ, 24UZ}});
    }

    SECTION("Bitwise negation on float fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(a: f32): void {
                let x = ~a;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{2UZ, 24UZ}});
    }

    SECTION("Comparing two unions directly fails") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(a: U, b: U): bool {
                return a == b;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{3UZ, 23UZ}});
    }

    SECTION("Comparing two structs directly fails") {
        helpers::expect_diagnostics(
            R"(
            const S = struct { a: i32 };
            const f = fn(a: S, b: S): bool {
                return a == b;
            };
        )",
            sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{3UZ, 23UZ}});
    }
}

TEST_CASE("Discard statement evaluating expression") {
    helpers::expect_accepted(R"(
        pub const test_fn = fn(): i32 {
            let mut x: i32 = 5;
            _ = x + 10;
            return x;
        };
    )");
}

TEST_CASE("A post-resolution error inside an imported generic's monomorph is attributed to the "
          "defining module") {
    const auto check_attributed{[](std::string_view dep_gh, sema::error expected) {
        const auto found{helpers::analysis_diagnostics(
            R"(import "dep.gh" as dep; pub const main = fn(): i32 { return dep.g(5u32); };)",
            {helpers::mock_file{.path = "dep.gh", .source = dep_gh}})};
        REQUIRE_FALSE(found.errors.empty());
        for (const auto& d : found.errors) {
            CHECK(d.get_error() == expected);
            CHECK(UNWRAP(d.origin()).path.filename() == "dep.gh");
        }
    }};

    SECTION("an operator on mismatched operands") {
        check_attributed(R"(
            pub const g = fn(x: auto): i32 {
                let y: bool = true;
                return @intCast(x % y);
            };
        )",
                         sema::error::OPERATOR_TYPE_MISMATCH);
    }

    SECTION("an assignment of a mismatched value") {
        check_attributed(R"(
            pub const g = fn(x: auto): i32 {
                let mut a: u16 = 0;
                a = x;
                return a;
            };
        )",
                         sema::error::TYPE_MISMATCH);
    }
}

TEST_CASE("saturating binary '+|' rejects float operands") {
    helpers::expect_diagnostics(
        "const c = 1.0f32 +| 2.0f32;",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 10UZ}});
}

TEST_CASE("saturating binary '<<|' rejects pointer operands") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^i32): void { _ = p <<| 1; };",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 34UZ}});
}

TEST_CASE("saturating compound '*|=' rejects boolean operands") {
    helpers::expect_diagnostics(
        "let mut b: bool = true; b *|= true;",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 24UZ}});
}

TEST_CASE("wrapping binary '+%' rejects float operands") {
    helpers::expect_diagnostics(
        "const c = 1.0f32 +% 2.0f32;",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 10UZ}});
}

TEST_CASE("wrapping binary '+%' rejects pointer operands") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^i32): void { _ = p +% 1; };",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 34UZ}});
}

TEST_CASE("wrapping compound '+%=' rejects boolean operands") {
    helpers::expect_diagnostics(
        "let mut b: bool = true; b +%= true;",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 24UZ}});
}

TEST_CASE("wrapping prefix '-%' rejects float operands") {
    helpers::expect_diagnostics(
        "const f = fn(some_f32: f32): void { _ = -%some_f32; };",
        sema::diagnostic{sema::error::OPERATOR_TYPE_MISMATCH, std::pair{0UZ, 40UZ}});
}

TEST_CASE("wrapping operators accept concrete and comptime integers") {
    helpers::expect_accepted("const c = 1 +% 2;");
    helpers::expect_accepted("const f = fn(a: u8, b: u8): u8 { return a +% b; };");
    helpers::expect_accepted("const f = fn(a: i8): i8 { return -%a; };");
    helpers::expect_accepted("const f = fn(a: u32): u32 { return -%a; };");
    helpers::expect_accepted("const f = fn(a: u8, b: u8): u8 { return a <<% b; };");
}

TEST_CASE("`++` concatenates two comptime byte-strings") {
    helpers::expect_accepted(R"(const s = "ab" ++ "cde";)");
}

TEST_CASE("`++` concatenates two comptime arrays of the same element type") {
    helpers::expect_accepted(R"(
        const a: [2]i32 = .{1, 2};
        const b: [3]i32 = .{3, 4, 5};
        const c = a ++ b;
    )");
}

TEST_CASE("`++` on non-array/slice operands is a compile error") {
    CHECK(helpers::raised("const x = 1 ++ 2;", sema::error::CONCAT_REQUIRES_ARRAY_OR_SLICE));
}

TEST_CASE("`++` on mismatched element types is a compile error") {
    CHECK(helpers::raised(R"(
        const a: [2]i32 = .{1, 2};
        const x = "ab" ++ a;
    )",
                          sema::error::CONCAT_ELEM_TYPE_MISMATCH));
}

TEST_CASE("`++` on a non-foldable operand is a compile error") {
    CHECK(helpers::raised(R"(
        const use = fn(s: []u8): void {
            let x = s ++ "y";
        };
    )",
                          sema::error::CONCAT_NOT_FOLDABLE));
}

TEST_CASE("A unary operator a vector's lanes don't take is rejected") {
    CHECK(helpers::raised(R"(
        const f = fn(): void { let v: @Vector(4, i32) = @splat(1); const w = !v; };
    )",
                          sema::error::OPERATOR_TYPE_MISMATCH));
}

TEST_CASE("Indexing a value that isn't a slice, array or pointer is rejected") {
    CHECK(helpers::raised(R"(
        const S = struct { x: i32 };
        const f = fn(): void { let mut s: S = .{ .x = 1 }; s[0] = 2; };
    )",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
