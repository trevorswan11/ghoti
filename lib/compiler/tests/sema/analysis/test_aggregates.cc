#include <concepts>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/statement.hh"
#include "compiler/gir/dumper.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/type.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/int128.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace { using sema::error; } // namespace

TEST_CASE("A by-value field of its own type is an infinite size cycle") {
    const auto run{helpers::analyze_rejected("const A = struct { a: A };")};
    CHECK(run.codes() == std::vector{error::CYCLIC_DEPENDENCY});
    CHECK(run.messages() ==
          std::vector<std::string>{
              "Field 'a' has an incomplete type; creates an infinite size cycle"});
}

TEST_CASE("A type whose layout reads its own size depends on itself") {
    const auto run{helpers::analyze_rejected("const A = struct { x: [@sizeOf(A)]u8 };")};
    CHECK(run.codes() == std::vector{error::CYCLIC_DEPENDENCY});
    CHECK(run.messages() == std::vector<std::string>{"the layout of 'struct' depends on itself"});
}

TEST_CASE("Types that point at themselves or each other resolve") {
    const auto run{helpers::analyze_accepted(R"(
        const N = struct { next: ^N, v: i32 };
        const A = struct {
            b: ^B,
            pub const k = @sizeOf(B);
        };
        const B = struct { a: ^A, x: i64 };
        const size_n = @sizeOf(N);
        const ka = A.k;
    )")};
    CHECK(run.int_value("size_n") == 16);
    CHECK(run.int_value("ka") == 16);
}

TEST_CASE("A declared type is named for its declaration") {
    const auto run{helpers::analyze_accepted(
        "const P = struct { x: i32 }; const E = enum { a }; const Q = P;")};
    CHECK(run.type_name("P") == "P");
    CHECK(run.type_name("E") == "E");
    CHECK(run.type_name("Q") == "P");
}

TEST_CASE("A field an initializer leaves out takes its default") {
    const auto run{helpers::analyze_accepted(R"(
        const P = struct { x: i32, y: i32 = 7 };
        const p = P{ .x = 1 };
        const py = p.y;
        const make = fn(a: i32): P { return .{ .x = a }; };
    )")};
    CHECK(run.int_value("py") == 7);
    CHECK(run.gir().contains("store 7,"));
}

TEST_CASE("An enum's values count up from the last one written") {
    const auto run{helpers::analyze_accepted(R"(
        const E = enum : u8 { a = 3, b, c = 10, d };
        const eb = E.b;
        const ed = E.d;
    )")};
    CHECK(run.int_value("eb") == 4);
    CHECK(run.int_value("ed") == 11);
}

TEST_CASE("A struct initializer names each field once, and every field without a default") {
    SECTION("A missing field") {
        const auto run{helpers::analyze_rejected(
            "const P = struct { x: i32, y: i32 }; const p = P{ .x = 1 };")};
        CHECK(run.codes() == std::vector{error::MISSING_FIELD});
        CHECK(run.messages() ==
              std::vector<std::string>{"Struct initializer missing required field: y"});
    }
    SECTION("An unknown field") {
        const auto run{helpers::analyze_rejected(
            "const P = struct { x: i32 }; const p = P{ .x = 1, .z = 2 };")};
        CHECK(run.codes() == std::vector{error::UNKNOWN_FIELD});
    }
    SECTION("A field named twice") {
        const auto run{helpers::analyze_rejected(
            "const P = struct { x: i32 }; const p = P{ .x = 1, .x = 2 };")};
        CHECK(run.codes() == std::vector{error::DUPLICATE_FIELD});
    }
}

TEST_CASE("A runtime index checks its bounds through the prelude's panic handler") {
    const auto run{
        helpers::analyze_accepted("const at = fn(a: [4]u8, i: usize): u8 { return a[i]; };")};
    const auto gir{run.gir()};
    CHECK(gir.contains("lt bool param.1, 4"));
    CHECK(gir.contains("call @panic_handler("));
    CHECK(gir.contains("fn panic_handler("));
}

TEST_CASE("A match at compile time binds a union's payload") {
    const auto run{helpers::analyze_accepted(R"(
        const U = union(enum) { a: i32, b: bool };
        const pick = fn(u: U): i32 {
            return match (u) {
                .a => |v| v,
                .b => 0,
            };
        };
        const five = pick(U{ .a = 5 });
        const zero = pick(.{ .b = true });
    )")};
    CHECK(run.int_value("five") == 5);
    CHECK(run.int_value("zero") == 0);
}

TEST_CASE("A runtime match must cover every value") {
    const auto run{helpers::analyze_rejected(R"(
        const Color = enum { red, green };
        const code = fn(c: Color): i32 { return match (c) { .red => 1 }; };
    )")};
    CHECK(run.codes() == std::vector{error::MISSING_FIELD});
}

TEST_CASE("An immutable `let` holding a struct is comptime-known on demand") {
    const auto run{helpers::analyze_accepted(R"(
        const P = struct { x: i32 };
        const f = fn(): i32 {
            let p = P{ .x = 4 };
            if comptime (p.x == 4) { return 1; }
            return 0;
        };
    )")};
    CHECK(run.gir().contains("ret i32 1"));
}

TEST_CASE("A range capture converts to a narrower integer that holds every value") {
    const auto run{helpers::analyze_accepted(R"(
        const take = fn(x: u8): i32 { return x; };
        const sum = fn(): i32 {
            let mut s: i32 = 0;
            for (200..=198) |i| { s += take(i); }
            return s;
        };
    )")};
    CHECK(run.gir().contains("int_cast u8"));
}

TEST_CASE("A mutable address of an immutable array element is an error") {
    const auto run{helpers::analyze_rejected(R"(
        const touch = fn(p: ^mut u8): void { *p = 3; };
        const f = fn(): void {
            let mut buf: [4]u8 = undefined;
            touch(^mut buf[0]);
        };
    )")};
    CHECK(run.codes() == std::vector{error::ASSIGNMENT_TO_CONST});
    CHECK(run.messages() ==
          std::vector<std::string>{
              "Cannot take a mutable address of an element of a non-mutable array or slice"});
}

TEST_CASE("Assigning a tagged union's field makes it the active one") {
    const auto run{helpers::analyze_accepted(R"(
        const U = union(enum) { flag: bool, val: i32 };
        const f = fn(): i32 {
            let mut u = U{ .flag = true };
            u.val = 7;
            return u.val;
        };
    )")};
    CHECK(run.gir().contains("store 1, "));
}

TEST_CASE("Untyped initializer arms of an `if` take the type the result needs") {
    const auto run{helpers::analyze_accepted(R"(
        const P = struct { x: i32, y: i32 };
        const pick = fn(hi: bool): P {
            return if (hi) .{ .x = 30, .y = 12 } else .{ .x = 1, .y = 1 };
        };
    )")};
    CHECK(run.gir().contains("store 30, "));
}

TEST_CASE("A mutable reference to an array views it as a mutable slice") {
    const auto run{helpers::analyze_accepted(R"(
        const bump = fn(s: []mut i32): void { s[0] = s[0] + 10; };
        const f = fn(): i32 {
            let mut arr = [3]mut i32{1, 2, 3};
            bump(&mut arr);
            return arr[0];
        };
    )")};
    CHECK(run.gir().contains("call @bump("));
}

TEST_CASE("A negative untyped integer wraps into an unsigned `@as`") {
    const auto run{helpers::analyze_accepted(R"(
        const A: u8 = @as(u8, -1);
        const B: u16 = @as(u16, -1);
    )")};
    CHECK(run.int_value("A") == 255);
    CHECK(run.int_value("B") == 65'535);
}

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

TEST_CASE("A type in a function can't use the function's runtime values") {
    CHECK(helpers::raised(R"(
        const f = fn(x: i32): i32 {
            const T = struct { pub const g = fn(): i32 { return x; }; };
            return T.g();
        };
        pub const main = fn(): i32 { return f(1); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("An array can't be initialized by field names") {
    CHECK(helpers::raised("const a: [2]i32 = .{ .x = 1, .y = 2 };", sema::error::TYPE_MISMATCH));
}

TEST_CASE("A field of a known scalar is rejected") {
    CHECK(helpers::raised("const x: i32 = 5; const y = x.foo;", sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const x = true; const y = x.foo;", sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
