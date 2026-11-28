#include <concepts>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using helpers::mock_file;
namespace {

constexpr std::string_view other_gh{R"(
pub const foo = fn(c: u8): []u8 { return ""; };

pub const BarE = enum {
    A,
    pub const bar = fn(&self, c: u8): []u8 { return ""; };
};

pub const BarU = union(enum) {
    A: i32,
    pub const bar = fn(&self, c: u8): []u8 { return ""; };
};

pub const BarS = struct {
    A: i32,
    pub let mut baz: i32 = 23;
    pub const bar = fn(&self, c: u8): []u8 { return ""; };
};
)"};

template <std::same_as<sema::diagnostic>... Ds>
auto test_access_fail(std::string_view input, Ds&&... diagnostics) -> void {
    helpers::expect_diagnostics(
        fmt::format(R"(import "other.gh" as other; {})", input),
        helpers::make_vector<mock_file>(mock_file{.path = "other.gh", .source = other_gh}),
        std::forward<Ds>(diagnostics)...);
}

} // namespace

TEST_CASE("Indirection in structural type resolution") {
    helpers::expect_accepted("const A = struct { a: ^B, }; const B = struct { b: ^A, };");
    helpers::expect_accepted("const A = struct { a: ^A, };");
    helpers::expect_accepted("const A = struct { a: ^A, const b = fn(c: A): i32 { return 0; }; };");
    helpers::expect_accepted(
        "const A = struct { a: ^@This(), const b = fn(c: ^A): i32 { return 0; }; };");
    helpers::expect_accepted(
        R"(const A = struct {
            a: ^A,
            const b = fn(&self, c: A): i32 {
                const dA = A;
                const uA = A;
                return 0;
            };
        };)");
}

TEST_CASE("An anonymous aggregate type may be followed by a default value") {
    SECTION("struct / union field") {
        helpers::expect_accepted(
            "const OpenFlags = struct { access: enum { read, write, read_write } = .read, };");
        helpers::expect_accepted(
            "const Wrap = struct { inner: struct { x: i32 } = .{ .x = 0 }, };");
    }

    SECTION("local declaration") {
        helpers::expect_accepted(
            "const f = fn(): void { let mut a: enum { lo, hi } = .lo; _ = a; };");
        helpers::expect_accepted(
            "const g = fn(): void { let mut a: struct { x: i32 } = .{ .x = 1 }; _ = a; };");
    }
}

TEST_CASE("Legal circular module-based access resolution") {
    constexpr std::string_view a_gh{R"(import "b.gh" as b; const A = struct { field: i32, };)"};
    constexpr std::string_view b_gh{R"(import "a.gh" as a; const B = struct { field: i32, };)"};

    helpers::expect_accepted(
        R"(import "a.gh" as a;)",
        helpers::make_vector<mock_file>(mock_file{.path = "a.gh", .source = a_gh},
                                        mock_file{.path = "b.gh", .source = b_gh}));
}

TEST_CASE("Access through non-user-type types") {
    test_access_fail(
        "let mut a: i32 = .z;",
        sema::diagnostic{
            "Can only access inner objects inside of structs, unions, and enums; found 'i32'",
            sema::error::TYPE_MISMATCH,
            std::pair{0UZ, 45UZ}});
}

TEST_CASE("Implicitly accessing unknown user-type fields/members") {
    const auto expected_diag = [](std::string_view type_name) -> sema::diagnostic {
        return {fmt::format("Type '{}' has no field named 'z'", type_name),
                sema::error::UNDECLARED_IDENTIFIER,
                std::pair{0UZ, 53UZ}};
    };

    test_access_fail("let mut a: other.BarE = .z;", expected_diag("BarE"));
    test_access_fail("let mut a: other.BarU = .z;", expected_diag("BarU"));
    test_access_fail("let mut a: other.BarS = .z;", expected_diag("BarS"));
}

TEST_CASE("Dot-accessing unknown user-type fields/members") {
    const auto expected_diag = [](std::string_view type_name) -> sema::diagnostic {
        return {fmt::format("Type '{}' has no field named 'z'", type_name),
                sema::error::UNDECLARED_IDENTIFIER,
                std::pair{0UZ, 51UZ}};
    };

    test_access_fail("let mut a = other.BarE.z;", expected_diag("BarE"));
    test_access_fail("let mut a = other.BarU.z;", expected_diag("BarU"));
    test_access_fail("let mut a = other.BarS.z;", expected_diag("BarS"));
}

TEST_CASE("Unknown array/slice members name the full type") {
    helpers::expect_diagnostics(
        "const a: [3]i32 = .{ 1, 2, 3 }; const b = a.nope;",
        sema::diagnostic{"A value of type '[3]i32' has no field named 'nope'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 44UZ}});
    helpers::expect_diagnostics("let mut s: []u8 = undefined; const b = s.nope;",
                                sema::diagnostic{"A value of type '[]u8' has no field named 'nope'",
                                                 sema::error::TYPE_MISMATCH,
                                                 std::pair{0UZ, 41UZ}});
}

TEST_CASE("Unknown member lookup in module") {
    test_access_fail("let mut a = other.BarF;",
                     sema::diagnostic{"Module 'other' has no member named 'BarF'",
                                      sema::error::UNDECLARED_IDENTIFIER,
                                      std::pair{0UZ, 46UZ}});
}

TEST_CASE("Incomplete type used during resolution") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {"Field 'a' has an incomplete type; creates an infinite size cycle",
                sema::error::CYCLIC_DEPENDENCY,
                std::pair{0UZ, col}};
    };

    const auto expected_b = [](usize col) -> sema::diagnostic {
        return {"Field 'b' has an incomplete type; creates an infinite size cycle",
                sema::error::CYCLIC_DEPENDENCY,
                std::pair{0UZ, col}};
    };

    SECTION("Structs") {
        helpers::expect_diagnostics("const A = struct { a: A, };", expected_diag(22));
        helpers::expect_diagnostics("const A = struct { a: @This(), };", expected_diag(22));
        helpers::expect_diagnostics("const A = struct { a: B, }; const B = struct { b: A, };",
                                    expected_b(50));
    }

    SECTION("Unions") {
        helpers::expect_diagnostics("const A = union(enum) { a: A, };", expected_diag(27));
        helpers::expect_diagnostics("const A = union(enum) { a: @This(), };", expected_diag(27));
        helpers::expect_diagnostics(
            "const A = union(enum) { a: B, }; const B = union(enum) { b: A, };", expected_b(60));
    }
}

TEST_CASE("Forward reference to a later struct field is reported as an ordering error, not a "
          "cyclic dependency") {
    helpers::expect_diagnostics(
        "const S = struct { a: @TypeOf(b), b: i32, };",
        sema::diagnostic{"'b' is a field; access it through an instance, e.g. `self.b`",
                         sema::error::UNDECLARED_IDENTIFIER,
                         std::pair{0UZ, 30UZ}});
}

TEST_CASE("A failed @cfg pass still lets type resolution run without a missing-sema-type crash") {
    SECTION("unknown cfg atom, aggregate bound to a const") {
        CHECK(helpers::raised("const S = struct { @cfg(debug) a: i32 else b: i32 };",
                              sema::error::CFG_UNKNOWN_ATOM));
    }

    SECTION("unknown cfg atom, anonymous aggregate as a bare statement") {
        CHECK(helpers::raised("struct { @cfg(debug) a: i32 else b: i32 };",
                              sema::error::CFG_UNKNOWN_ATOM));
    }

    SECTION("ill-typed cfg comparison against a string, anonymous aggregate") {
        CHECK(helpers::raised("union(enum) { @cfg(os == \"linux\") a: i32 else b: i32 };",
                              sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    }

    SECTION("failed cfg statement inside a test block") {
        CHECK(helpers::raised("test { const S = struct { @cfg(debug) a: i32 else b: i32 }; }",
                              sema::error::CFG_UNKNOWN_ATOM));
    }
}

TEST_CASE("Initializer expression in various resolution contexts") {
    SECTION("Out of place access-related expressions") {
        helpers::expect_diagnostics(
            ".{};",
            sema::diagnostic{
                "Initializer expression requires a known type; provide an explicit type "
                "or use in a typed context",
                sema::error::TYPE_MISMATCH,
                std::pair{0UZ, 1UZ}});
    }

    SECTION("Initializer with incomplete type") {
        const auto expected_diag = [](usize col) -> sema::diagnostic {
            return {"Cannot initialize an incomplete type",
                    sema::error::CYCLIC_DEPENDENCY,
                    std::pair{0UZ, col}};
        };

        DISCARD(expected_diag);
        helpers::expect_diagnostics("const S = struct { a: auto = @This(){}, };",
                                    sema::diagnostic{"'S' is used during its own resolution",
                                                     sema::error::CYCLIC_DEPENDENCY,
                                                     std::pair{0UZ, 36UZ}});
        helpers::expect_diagnostics(
            "const S = struct { a: @This() = .{}, };",
            sema::diagnostic{"Field 'a' has an incomplete type; creates an infinite size cycle",
                             sema::error::CYCLIC_DEPENDENCY,
                             std::pair{0UZ, 33UZ}});
    }

    SECTION("Union & enum type restrictions") {
        helpers::expect_diagnostics(
            "const U = union(enum) { A: i32, B: i32, }; const u = U{ .A = 1, .B = 2 };",
            sema::diagnostic{"A union initializer must set exactly one field",
                             sema::error::TYPE_MISMATCH,
                             std::pair{0UZ, 54UZ}});

        helpers::expect_diagnostics(
            "const E = enum { A, }; const e = E{};",
            sema::diagnostic{"Enums cannot be initialized with an initializer expression as they "
                             "lack member variables",
                             sema::error::ARITY_MISMATCH,
                             std::pair{0UZ, 34UZ}});
    }

    SECTION("Struct type restrictions") {
        constexpr std::string_view input{"const S = struct { a: i32, b: i64 = 3, c: bool,};"};
        helpers::expect_accepted(
            fmt::format("{} const a: S = .{{.a = 2, .b = 3, .c = false, }};", input));

        helpers::expect_diagnostics(
            fmt::format("{} const a: S = .{{.a = 2, .b = 3, .c = false, .c = true, }};", input),
            sema::diagnostic{"Struct initializer contains duplicate field: c",
                             sema::error::DUPLICATE_FIELD,
                             std::pair{0UZ, 64UZ}});
        helpers::expect_diagnostics(
            fmt::format("{} const a: S = .{{.a = 2, .b = 3, .c = false, .c = true, .a = 34 }};",
                        input),
            sema::diagnostic{"Struct initializer contains duplicate fields: c, a",
                             sema::error::DUPLICATE_FIELD,
                             std::pair{0UZ, 64UZ}});

        helpers::expect_diagnostics(fmt::format("{} const a: S = .{{ .a = 2, }};", input),
                                    sema::diagnostic{"Struct initializer missing required field: c",
                                                     sema::error::MISSING_FIELD,
                                                     std::pair{0UZ, 64UZ}});
        helpers::expect_diagnostics(
            fmt::format("{} const a: S = .{{ .b = 2, }};", input),
            sema::diagnostic{"Struct initializer missing required fields: a, c",
                             sema::error::MISSING_FIELD,
                             std::pair{0UZ, 64UZ}});

        helpers::expect_diagnostics(
            fmt::format("{} const a: S = .{{ .a = 2, .c = true, .d = 2 }};", input),
            sema::diagnostic{"Struct initializer contains unknown field: d",
                             sema::error::UNKNOWN_FIELD,
                             std::pair{0UZ, 64UZ}});
    }
}

TEST_CASE("Illegal circular module-based access resolution") {
    constexpr std::string_view a_gh{R"(import "b.gh" as b; pub const A = struct { field: b.B, };)"};
    constexpr std::string_view b_gh{R"(import "a.gh" as a; pub const B = struct { field: a.A, };)"};

    // Only the cycle is reported, not each importer along the chain
    const auto found{helpers::analysis_diagnostics(
        R"(import "a.gh" as a; const A = a.A;)",
        {mock_file{.path = "a.gh", .source = a_gh}, mock_file{.path = "b.gh", .source = b_gh}})};
    REQUIRE_FALSE(found.errors.empty());
    for (const auto& d : found.errors) { CHECK(d.get_error() == sema::error::CYCLIC_DEPENDENCY); }
}

} // namespace ghoti::tests
