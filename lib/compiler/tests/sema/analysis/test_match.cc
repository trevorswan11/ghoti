#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Mutating a plain match arm capture is always rejected") {
    SECTION("Union field, mutable union") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|v|) => { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 32UZ}});
    }

    SECTION("Union field, const union") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let u = U{ .a = 5 };
                match (u) {
                    .a(|v|) => { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 32UZ}});
    }

    SECTION("Whole-value (non-union), mutable scrutinee") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let mut x: i32 = 1;
                match (x) {
                    1 |v| => { v = 2; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{4UZ, 31UZ}});
    }

    SECTION("Whole-value (non-union), const scrutinee") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                let x: i32 = 1;
                match (x) {
                    1 |v| => { v = 2; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant variable",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{4UZ, 31UZ}});
    }
}

TEST_CASE("Mutating a match arm capture by reference/pointer") {
    SECTION("By mutable reference succeeds") {
        helpers::expect_accepted(R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|&mut v|) => { v = 10; },
                    _ => {},
                };
            };
        )");
    }

    SECTION("By const reference is rejected") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|&v|) => { v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant memory through reference",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 33UZ}});
    }

    SECTION("By mutable pointer succeeds") {
        helpers::expect_accepted(R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|^mut v|) => { *v = 10; },
                    _ => {},
                };
            };
        )");
    }

    SECTION("By const pointer is rejected") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32 };
            const f = fn(): void {
                let mut u = U{ .a = 5 };
                match (u) {
                    .a(|^v|) => { *v = 10; },
                    _ => {},
                };
            };
        )",
            sema::diagnostic{"Cannot assign to constant memory through pointer",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{5UZ, 33UZ}});
    }
}

using mock_file = helpers::mock_file;

TEST_CASE("Resolving well-formed enum matching") {
    helpers::expect_accepted(
        "const E = enum { a }; const f = fn(v: E): void { _ = match (v) { .a => 5 }; };");
    helpers::expect_accepted("const E = enum { a, b }; const f = fn(v: E): void { _ = match (v) { "
                             ".a => 5, .b => 6 }; };");
    helpers::expect_accepted("const E = enum { a, b }; const f = fn(v: E): void { _ = match (v) { "
                             ".a => 5, _ => 6 }; };");
    helpers::expect_accepted("const E = enum { a, b, _ }; const f = fn(v: E): void { _ = match (v) "
                             "{ .a => 5, _ => 6 }; };");
}

TEST_CASE("Resolving a match on a compile-time type value") {
    helpers::expect_accepted("const T = i32; _ = match (T) { i32 => 1, bool => 2, _ => 0 };");
    helpers::expect_accepted("const T = ^i32; _ = match (T) { i32 => 1, ^i32 => 2, _ => 0 };");
    // A non-selected arm may reference undeclared names; it is never type-checked.
    helpers::expect_accepted(
        "const T = i32; _ = match (T) { i32 => 1, bool => nope_not_real, _ => 0 };");
}

TEST_CASE("A match on a type requires a catch-all arm") {
    helpers::expect_diagnostics("const T = i32; _ = match (T) { i32 => 1, bool => 2 };",
                                sema::diagnostic{"A 'match' on a type requires a catch-all '_' arm",
                                                 sema::error::ILLEGAL_MATCH_PATTERN,
                                                 std::pair{0UZ, 19UZ}});
}

TEST_CASE("A match on a type rejects value patterns and captures") {
    helpers::expect_diagnostics(
        "const T = i32; _ = match (T) { 5 => 1, _ => 0 };",
        sema::diagnostic{"A 'match' on a type expects every arm pattern to be a type",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{0UZ, 31UZ}});
    helpers::expect_diagnostics("const T = i32; _ = match (T) { i32 |x| => 1, _ => 0 };",
                                sema::diagnostic{"A 'match' on a type cannot bind a capture",
                                                 sema::error::ILLEGAL_MATCH_PATTERN,
                                                 std::pair{0UZ, 39UZ}});
}

TEST_CASE("Resolving well-formed union matching") {
    helpers::expect_accepted("const U = union(enum) { a: i32 }; const f = fn(v: U): void { _ = "
                             "match (v) { .a => 5 }; };");
    helpers::expect_accepted("const U = union(enum) { a: i32, b: i64 }; const f = fn(v: U): void { "
                             "_ = match (v) { .a => 5, .b => 4 }; };");
    helpers::expect_accepted("const U = union(enum) { a: i32, b: i64 }; const f = fn(v: U): void { "
                             "_ = match (v) { .a => 5, _ => 4 }; };");
}

TEST_CASE("Resolving well-formed builtin-type matching") {
    SECTION("Bools") {
        helpers::expect_accepted("_ = match (true) { true => {}, false => {} };");
        helpers::expect_accepted("_ = match (true) { true => {}, _ => {} };");
    }

    SECTION("Bytes") {
        std::ostringstream arms;
        for (usize i{0}; i < 256; ++i) { fmt::print(arms, "{} => 0,", i); }
        const auto input{fmt::format("_ = match(@as(u8, '0')) {{ {} }};", arms.view())};
        helpers::expect_accepted(input);
        helpers::expect_accepted("_ = match ('0') { 0 => {}, _ => {} };");
        helpers::expect_accepted("_ = match (@as(u8, '0')) { 0 => {}, _ => {} };");
    }
}

TEST_CASE("Resolving match arm captures with reference/pointer modifiers") {
    helpers::expect_accepted("const U = union(enum) { a: i32 }; let mut u = U{ .a = 5 }; _ = "
                             "match (u) { .a(|&v|) => v };");
    helpers::expect_accepted("const U = union(enum) { a: i32 }; let mut u = U{ .a = 5 }; _ = match "
                             "(u) { .a(|&mut v|) => v };");
    helpers::expect_accepted("const U = union(enum) { a: i32 }; let mut u = U{ .a = 5 }; _ = "
                             "match (u) { .a(|^v|) => *v };");
    helpers::expect_accepted("const U = union(enum) { a: i32 }; let mut u = U{ .a = 5 }; _ = match "
                             "(u) { .a(|^mut v|) => *v };");

    // Whole-value (non-union) captures accept the same modifiers
    helpers::expect_accepted("let mut x: i32 = 1; _ = match (x) { 1 |&mut v| => v, _ => 0 };");
}

TEST_CASE("Illegal mutable capture of an immutable match arm value") {
    SECTION("By mutable reference, union field") {
        helpers::expect_diagnostics(
            "const U = union(enum) { a: i32 }; const u = U{ .a = 5 }; _ = match (u) { .a(|&mut "
            "v|) => v "
            "};",
            sema::diagnostic{"Cannot capture an immutable value by mutable reference",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{0UZ, 85UZ}});
    }

    SECTION("By mutable pointer, union field") {
        helpers::expect_diagnostics(
            "const U = union(enum) { a: i32 }; const u = U{ .a = 5 }; _ = match (u) { .a(|^mut "
            "v|) => *v "
            "};",
            sema::diagnostic{"Cannot capture an immutable value by mutable pointer",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{0UZ, 85UZ}});
    }

    SECTION("By mutable reference, whole value") {
        helpers::expect_diagnostics(
            "const x: i32 = 1; _ = match (x) { 1 |&mut v| => v, _ => 0 };",
            sema::diagnostic{"Cannot capture an immutable value by mutable reference",
                             sema::error::ASSIGNMENT_TO_CONST,
                             std::pair{0UZ, 45UZ}});
    }
}

TEST_CASE("Illegal match over an untagged union") {
    helpers::expect_diagnostics(
        "const U = extern union { a: i32, b: i64 }; const f = fn(v: U): void { _ = match (v) { .a "
        "=> 5, .b => 4 }; };",
        sema::diagnostic{"Cannot match on an untagged union; it has no runtime tag",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 54UZ}});
}

TEST_CASE("Illegal resolved enum matcher type") {
    SECTION("Non-exhaustive") {
        helpers::expect_diagnostics(
            "const E = enum { a, _ }; const f = fn(v: E): void { _ = match (v) { 3 => 5 }; };",
            sema::diagnostic{
                "A pattern of type 'comptime_int' can't match a value of type 'E'",
                sema::error::ILLEGAL_MATCH_PATTERN,
                std::pair{0UZ, 29UZ},
            });
    }

    SECTION("Duplicate enumerations") {
        const auto expected_diag = [](std::string_view, usize col) -> sema::diagnostic {
            return {
                "This match arm pattern can never match; an earlier arm covers it",
                sema::error::ILLEGAL_MATCH_PATTERN,
                std::pair{0UZ, col},
            };
        };

        helpers::expect_diagnostics("const E = enum { a }; const f = fn(v: E): void { _ = match "
                                    "(v) { .a => 5, .a => 4 }; };",
                                    expected_diag(": a", 26UZ));
        helpers::expect_diagnostics("const E = enum { a, b }; const f = fn(v: E): void { _ = match "
                                    "(v) { .a => 5, .a => 4, .b => 3, .b => 2 }; };",
                                    expected_diag("s: a, b", 29UZ));
    }

    SECTION("Unknown enumerations") {
        const auto expected_diag = [](std::string_view member) -> sema::diagnostic {
            return {
                fmt::format("Type 'E' has no field named '{}'", member),
                sema::error::UNDECLARED_IDENTIFIER,
                std::pair{0UZ, 47UZ},
            };
        };

        helpers::expect_diagnostics("const E = enum { a }; const f = fn(v: E): void { _ = match "
                                    "(v) { .a => 5, .b => 4 }; };",
                                    expected_diag("b"));
        helpers::expect_diagnostics("const E = enum { a }; const f = fn(v: E): void { _ = match "
                                    "(v) { .a => 5, .b => 4, .c => 3 }; };",
                                    expected_diag("b"));
    }
}

TEST_CASE("Illegal resolved union matcher type") {
    SECTION("Pattern ast node restriction") {
        helpers::expect_diagnostics(
            "const U = union(enum) { a: i32 }; const f = fn(v: U): void { _ = match (v) { 3 => 5 "
            "}; };",
            sema::diagnostic{
                "Match arm may only name a variant of the union in this context",
                sema::error::ILLEGAL_MATCH_PATTERN,
                std::pair{0UZ, 50UZ},
            });
    }

    SECTION("Duplicate fields") {
        const auto expected_diag = [](std::string_view, usize col) -> sema::diagnostic {
            return {
                "This match arm pattern can never match; an earlier arm covers it",
                sema::error::ILLEGAL_MATCH_PATTERN,
                std::pair{0UZ, col},
            };
        };

        helpers::expect_diagnostics("const U = union(enum) { a: i32 }; const f = fn(v: U): void { "
                                    "_ = match (v) { .a => 5, .a => 4 }; };",
                                    expected_diag(": a", 38UZ));
        helpers::expect_diagnostics(
            "const U = union(enum) { a: i32, b: i64 }; const f = fn(v: U): void { _ = match (v) { "
            ".a => 5, .a => 4, .b => 3, .b => 2 }; };",
            expected_diag("s: a, b", 46UZ));
    }

    SECTION("Missing fields") {
        const auto expected_diag = [](std::string_view suffix, usize col) -> sema::diagnostic {
            return {
                fmt::format("Match expression is non-exhaustive; missing: {}", suffix),
                sema::error::MISSING_FIELD,
                std::pair{0UZ, col},
            };
        };

        helpers::expect_diagnostics("const U = union(enum) { a: i32, b: i64 }; const f = fn(v: U): "
                                    "void { _ = match (v) { .a => 5 }; };",
                                    expected_diag(".b", 46UZ));
        helpers::expect_diagnostics("const U = union(enum) { a: i32, b: i64, c: f32 }; const f = "
                                    "fn(v: U): void { _ = match (v) { .a => 5 }; };",
                                    expected_diag(".b, .c", 54UZ));
    }

    SECTION("Unknown fields") {
        const auto expected_diag = [](std::string_view member) -> sema::diagnostic {
            return {
                fmt::format("Type 'U' has no field named '{}'", member),
                sema::error::UNDECLARED_IDENTIFIER,
                std::pair{0UZ, 59UZ},
            };
        };

        helpers::expect_diagnostics("const U = union(enum) { a: i32 }; const f = fn(v: U): void { "
                                    "_ = match (v) { .a => 5, .b => 4 }; };",
                                    expected_diag("b"));
        helpers::expect_diagnostics("const U = union(enum) { a: i32 }; const f = fn(v: U): void { "
                                    "_ = match (v) { .a => 5, .b => 4, .c => 3 }; };",
                                    expected_diag("b"));
    }
}

TEST_CASE("Illegal match arms with primitives") {
    SECTION("Required catch-all") {
        // Every value outside the arms is missing, which a known subject runs into right away
        const auto missing = [](std::string_view ranges) -> sema::diagnostic {
            return {fmt::format("Match expression is non-exhaustive; missing: {}", ranges),
                    sema::error::MISSING_FIELD,
                    std::pair{0UZ, 4UZ}};
        };
        constexpr std::string_view SIGNED{"-9223372036854775808..=2, 4..=9223372036854775807"};
        constexpr std::string_view UNSIGNED{"0..=2, 4..=18446744073709551615"};

        helpers::expect_diagnostics("_ = match (1) { 3 => 5 };",
                                    sema::diagnostic{"No match arm matched the value",
                                                     sema::error::COMPTIME_EVALUATION_FAILED,
                                                     std::pair{0UZ, 4UZ}});
        helpers::expect_diagnostics("_ = match (1i64) { 3 => 5 };", missing(SIGNED));
        helpers::expect_diagnostics("_ = match (1z) { 3 => 5 };", missing(SIGNED));
        helpers::expect_diagnostics("_ = match (1u32) { 3 => 5 };",
                                    missing("0..=2, 4..=4294967295"));
        helpers::expect_diagnostics("_ = match (1u64) { 3 => 5 };", missing(UNSIGNED));
        helpers::expect_diagnostics("_ = match (1UZ) { 3 => 5 };", missing(UNSIGNED));
    }

    SECTION("Optional catch-all") {
        helpers::expect_diagnostics(
            "_ = match (1u8) { 3 => 5 };",
            sema::diagnostic{"Match expression is non-exhaustive; missing: 0..=2, 4..=255",
                             sema::error::MISSING_FIELD,
                             std::pair{0UZ, 11UZ}});
        helpers::expect_diagnostics(
            "_ = match (false) { true => 5 };",
            sema::diagnostic{"Match expression is non-exhaustive; missing: false",
                             sema::error::MISSING_FIELD,
                             std::pair{0UZ, 11UZ}});
        helpers::expect_diagnostics(
            "_ = match (false) { 3 => 5 };",
            sema::diagnostic{"A pattern of type 'comptime_int' can't match a value of type 'bool'",
                             sema::error::ILLEGAL_MATCH_PATTERN,
                             std::pair{0UZ, 20UZ}});
    }
}

TEST_CASE("Illegal resolved builtin matcher type") {
    SECTION("A float without a `_` arm") {
        helpers::expect_diagnostics(
            "_ = match (2.3f32) { 3 => 5 };",
            sema::diagnostic{"A match on a float needs a `_` arm, since no set of values covers "
                             "every float",
                             sema::error::ILLEGAL_MATCH_PATTERN,
                             std::pair{0UZ, 11UZ}});
    }

    SECTION("Empty types") {
        const auto expected_diag = [] -> sema::diagnostic {
            return {
                "Empty types cannot be matched on",
                sema::error::TYPE_MISMATCH,
                std::pair{0UZ, 11UZ},
            };
        };

        helpers::expect_diagnostics("_ = match ({}) { 3 => 5 };", expected_diag());
        helpers::expect_diagnostics("_ = match (undefined) { 3 => 5 };", expected_diag());
    }
}

TEST_CASE("Resolving well-formed range matching") {
    helpers::expect_accepted(
        "let mut x: i32 = 0; _ = match (x) { 0..5 => 1, 5..10 => 2, _ => 0 };");
    helpers::expect_accepted("let mut x: u8 = 0; _ = match (x) { 0..=4 |v| => v, _ => 0 };");
    helpers::expect_accepted("let mut x: i32 = 0; let mut lo = 1; let mut hi = 8; _ = match "
                             "(x) { lo..hi => 1, _ => 0 };");
}

TEST_CASE("Resolving a 'match comptime'") {
    helpers::expect_accepted(
        "const T = i32; _ = match comptime (T) { i32 => 1, bool => not_real, _ => 0 };");
    helpers::expect_accepted(
        "const N = 2; _ = match comptime (N) { 1 => 10, 2 => 20, 3 => bad, _ => 0 };");
    helpers::expect_accepted("const N = 2; _ = match comptime (N) { 1 |v|, 2 |v| => v, _ => 0 };");
}

TEST_CASE("Illegal 'match comptime'") {
    helpers::expect_diagnostics(
        "let mut x: i32 = 0; _ = match comptime (x) { 1 => 2, _ => 0 };",
        sema::diagnostic{"'match comptime' requires a compile-time-known scrutinee",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 40UZ}});
    helpers::expect_diagnostics("const N = 9; _ = match comptime (N) { 1 => 10, 2 => 20 };",
                                sema::diagnostic{"No match arm matched the value",
                                                 sema::error::COMPTIME_EVALUATION_FAILED,
                                                 std::pair{0UZ, 17UZ}});
    helpers::expect_diagnostics("const T = i32; _ = match comptime (T) { i32 |t| => 1, _ => 0 };",
                                sema::diagnostic{"A 'match' on a type cannot bind a capture",
                                                 sema::error::ILLEGAL_MATCH_PATTERN,
                                                 std::pair{0UZ, 48UZ}});
    helpers::expect_diagnostics(
        "const N = 1; _ = match comptime (N) { 1 |&mut v| => v, _ => 0 };",
        sema::diagnostic{"A type or untyped value is captured as a value, without a reference "
                         "or pointer modifier",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{0UZ, 49UZ}});
}

TEST_CASE("Resolving multi-value match arms") {
    helpers::expect_accepted(
        "let mut x: i32 = 0; _ = match (x) { 1 |v|, 2 |v|, 3 |v| => v, _ => 0 };");
    helpers::expect_accepted("let mut x: i32 = 0; _ = match (x) { 0 |v|, 5..9 |v| => v, _ => 0 };");
    helpers::expect_accepted("const U = union(enum) { a: i32, b: i32 }; let mut u = U{ .a = 1 }; "
                             "_ = match (u) { .a(|v|), .b(|v|) => v };");
}

TEST_CASE("A multi-variant capture requires one shared payload type") {
    helpers::expect_diagnostics(
        "const U = union(enum) { a: i32, b: bool }; let mut u = U{ .a = 1 }; "
        "_ = match (u) { .a(|v|), .b(|v|) => v };",
        sema::diagnostic{"Every alternative of a match arm must bind the same names with the "
                         "same types",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{0UZ, 95UZ}});
}

TEST_CASE("A void variant's payload is matched like any other") {
    constexpr std::string_view decls{"const U = union(enum) { a: i32, b: void }; "};
    for (const std::string_view arm :
         {".b(|x|) => { _ = x; }", ".b(_) => {}", ".b |x| => { _ = x; }"}) {
        helpers::expect_accepted(fmt::format(
            "{}const f = fn(u: U): void {{ match (u) {{ .a => {{}}, {} }} }};", decls, arm));
    }
}

TEST_CASE("Arm patterns may partly overlap, taking the first") {
    helpers::expect_accepted("let mut x: i32 = 0; _ = match (x) { 0, 4 => 1, 4..8 => 2, _ => 0 };");
    helpers::expect_accepted("let mut x: i32 = 0; _ = match (x) { 1..5 => 1, 3..8 => 2, _ => 0 };");
}

TEST_CASE("Illegal range match arms") {
    helpers::expect_diagnostics(
        "let mut b = true; _ = match (b) { 0..1 => 1, _ => 0 };",
        sema::diagnostic{"Range patterns are only valid when matching on an integer, byte or float "
                         "value",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{0UZ, 34UZ}});
    helpers::expect_diagnostics(
        "let mut x: i32 = 0; _ = match (x) { 5..1 => 1, _ => 0 };",
        sema::diagnostic{"Range pattern is empty; its lower bound exceeds its upper bound",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{0UZ, 36UZ}});
    helpers::expect_diagnostics("let mut x: i32 = 0; _ = match (x) { 0..5 => 1, 3 => 2, _ => 0 };",
                                sema::diagnostic{"This match arm pattern can never match; an "
                                                 "earlier arm covers it",
                                                 sema::error::ILLEGAL_MATCH_PATTERN,
                                                 std::pair{0UZ, 47UZ}});
}

TEST_CASE("Illegal resolved arbitrary matcher type") {
    const auto expected_diag = [](std::string_view type_name, usize col) -> sema::diagnostic {
        return {
            fmt::format("Can only match on enums, unions, structs, arrays, slices, and certain "
                        "primitive types; found '{}'",
                        type_name),
            sema::error::TYPE_MISMATCH,
            std::pair{0UZ, col},
        };
    };

    // A `type`-valued scrutinee is now a compile-time type match, which needs a `_` arm.
    helpers::expect_diagnostics("_ = match (@TypeOf(i32)) { 3 => 5 };",
                                sema::diagnostic{"A 'match' on a type requires a catch-all '_' arm",
                                                 sema::error::ILLEGAL_MATCH_PATTERN,
                                                 std::pair{0UZ, 4UZ}});
    helpers::expect_diagnostics("_ = match (^4) { 3 => 5 };", expected_diag("^i32", 4));
    // A function value is matched by its patterns, none of which a number can be
    const auto no_number{sema::diagnostic{
        "A pattern of type 'comptime_int' can't match a value of type 'fn(): void'",
        sema::error::ILLEGAL_MATCH_PATTERN,
        std::pair{0UZ, 52UZ}}};
    helpers::expect_diagnostics("let mut a: fn(): void = undefined; _ = match (&a) { 3 => 5 };",
                                sema::diagnostic{no_number});
    helpers::expect_diagnostics("let mut a: fn(): void = undefined; _ = match (a) { 3 => 5 };",
                                sema::diagnostic{no_number});
    helpers::expect_accepted("let mut x = 4; _ = match (&mut x) { 3 => 5, _ => 0 };");
    helpers::expect_diagnostics(
        "import std; _ = match (std) { 3 => 5 };",
        helpers::make_vector<mock_file>(mock_file{"std.gh", "pub extern let mut a: i32;", "std"}),
        sema::diagnostic{
            "Empty types cannot be matched on", sema::error::TYPE_MISMATCH, std::pair{0UZ, 16UZ}});
}

TEST_CASE("A match whose decision tree outgrows its budget is reported instead of lowered") {
    // Each row's ranges cut every column again, so the tree grows with the cube of the rows
    std::string rows;
    for (usize i{0}; i < 120; ++i) {
        rows += fmt::format("        .{{ .a = {0}.., .b = {0}.., .c = {0}.. }} => {0},\n", i);
    }
    helpers::expect_diagnostics(
        fmt::format(R"(const P = struct {{ pub a: u8, pub b: u8, pub c: u8 }};
const f = fn(p: P): i32 {{
    return match (p) {{
{}        _ => 0,
    }};
}};
)",
                    rows),
        sema::diagnostic{"This match is too complex to check; split it into smaller matches",
                         sema::error::ILLEGAL_MATCH_PATTERN,
                         std::pair{2UZ, 11UZ}});
}

TEST_CASE("A match's GIR keeps only the copies, checks and arms it uses") {
    const auto count{[](std::string_view text, std::string_view what) {
        usize n{0};
        for (auto at{text.find(what)}; at != std::string_view::npos; at = text.find(what, at + 1)) {
            ++n;
        }
        return n;
    }};

    SECTION("a destructuring declares its names from their paths, so its match copies none") {
        auto ctx{helpers::checked_program(R"(
            const P = struct { x: i32, y: i32 };
            pub const f = fn(point: P): i32 {
                let .{ .x = |x|, .y = |y| } = point;
                return x * y;
            };
        )")};
        CHECK(count(helpers::dump_named_fn(*ctx, "f"), "alloca i32") == 0);
    }

    SECTION("a let-else reads the payload its match proved without checking the tag again") {
        auto ctx{helpers::checked_program(R"(
            const R = builtin.Result(i32, i32);
            pub const f = fn(r: R): i32 {
                let .ok(|n|) = r else |.err(|e|)| return e;
                return n;
            };
            pub const g = fn(r: R): i32 { return r.ok; };
        )")};
        CHECK(count(helpers::dump_named_fn(*ctx, "f"), "inactive union field") == 0);
        CHECK(count(helpers::dump_named_fn(*ctx, "g"), "inactive union field") == 1);
    }

    SECTION("an arm the tree never reaches gets no body") {
        auto ctx{helpers::checked_program(R"(
            const Color = enum { red, green, blue };
            const weight = fn(comptime c: Color): i32 {
                return match comptime (c) { .red => 1, .green => 2, .blue => 3 };
            };
            pub const f = fn(c: Color): i32 {
                return match (c) { .red => 4, unroll |x| => weight(x) };
            };
        )")};
        for (const auto& fn : helpers::program_gir(*ctx).get_functions()) {
            for (const auto& seg : fn->get_segments()) {
                CAPTURE(fn->get_name());
                CHECK(seg->has_terminator());
            }
        }
    }
}

} // namespace ghoti::tests
