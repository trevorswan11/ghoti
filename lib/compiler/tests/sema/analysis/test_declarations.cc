#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`using` can name an ordinary binding") {
    helpers::expect_accepted("const using = 3; const x: i32 = using;");
}

TEST_CASE("A `const` alias names a value or a type by what its right-hand side denotes") {
    helpers::expect_accepted("const BASE = 42; const K = BASE; const x: i32 = K;");
    helpers::expect_accepted("const S = struct { x: i32 }; const T = S; let mut t: T = undefined;");
    helpers::expect_accepted("const Byte = u8; const b: Byte = 7;");
}

TEST_CASE("Unary expression resolution") {
    helpers::expect_accepted("let mut a: ^i32 = undefined; _ = *a;");
    helpers::expect_accepted("_ = !true;");
    helpers::expect_accepted("_ = ~1;");
    helpers::expect_accepted("_ = -1;");

    helpers::expect_diagnostics("let mut a: i32 = undefined; _ = *a;",
                                sema::diagnostic{"Cannot dereference a value of type 'i32'",
                                                 sema::error::TYPE_MISMATCH,
                                                 std::pair{0UZ, 32UZ}});
}

TEST_CASE("Undeclared identifier usage") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {
            "Use of undeclared identifier 'b'",
            sema::error::UNDECLARED_IDENTIFIER,
            std::pair{0UZ, col},
        };
    };

    helpers::expect_diagnostics("const a = b;", expected_diag(10));
    helpers::expect_diagnostics("const a = ^b;", expected_diag(11));
}

TEST_CASE("Defer body jump rejection") {
    helpers::expect_diagnostics("fn(): void { defer { return; } }",
                                sema::diagnostic{"cannot 'return' from inside a 'defer' body",
                                                 sema::error::DEFER_BODY_JUMP,
                                                 std::pair{0UZ, 21UZ}});

    helpers::expect_diagnostics("fn(): void { while (true) { defer { break; } } }",
                                sema::diagnostic{"cannot 'break' from inside a 'defer' body",
                                                 sema::error::DEFER_BODY_JUMP,
                                                 std::pair{0UZ, 36UZ}});

    helpers::expect_diagnostics("fn(): void { while (true) { defer { continue; } } }",
                                sema::diagnostic{"cannot 'continue' from inside a 'defer' body",
                                                 sema::error::DEFER_BODY_JUMP,
                                                 std::pair{0UZ, 36UZ}});

    helpers::expect_diagnostics(
        R"(
const R = union(enum) { ok: i32, err: i32 };
impl builtin.Unwrappable for R {
    const Output = i32;
    const Residual = i32;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, i32) {
        return match (self) {
            .ok => |&mut? v| .{ .@"continue" = v },
            .err => |e| .{ .@"break" = e },
        };
    };
}
impl builtin.Rewrappable for R {
    const From = i32;
    pub const from_residual = fn(r: i32): @This() { return .{ .err = r }; };
}
const f = fn(): R {
    defer {
        let r = R{ .ok = 1 };
        _ = r?;
    }
    return R{ .ok = 0 };
};
)",
        sema::diagnostic{"cannot use '?' operator inside a 'defer' body",
                         sema::error::DEFER_BODY_JUMP,
                         std::pair{19UZ, 12UZ}});

    SECTION("Loops and local blocks inside defer are allowed to use break and continue") {
        helpers::expect_accepted(R"(
fn(): void {
    defer {
        while (true) {
            break;
            continue;
        }
        blk: {
            break :blk;
        }
    }
}
)");
    }
}

TEST_CASE("Call resolution edge cases") {
    helpers::expect_accepted(
        "@sizeOf(blk: { if (1 + 1 == 2) { break :blk i32; } else { break :blk f64; } });");
    helpers::expect_accepted("@TypeOf([]i32);");
    helpers::expect_diagnostics("const a = b; const c = a();",
                                sema::diagnostic{"Use of undeclared identifier 'b'",
                                                 sema::error::UNDECLARED_IDENTIFIER,
                                                 std::pair{0UZ, 10UZ}});
}

TEST_CASE("Loop resolution") {
    helpers::expect_accepted("const a = l: loop { let foo = 42; break :l; };");
    helpers::expect_diagnostics(
        "const f = fn(): void { for (23) |_| { let mut a: i32 = undefined; } };",
        sema::diagnostic{"A `for` iterates over ranges, arrays and slices, not a 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 28UZ}});
}

TEST_CASE("Duplicate test name") {
    helpers::expect_diagnostics(
        R"(test "TEST ME" { let mut a: i32 = undefined; } test "TEST ME" { let mut a: i32 = undefined; })",
        sema::diagnostic{"Duplicate test block named 'TEST ME'; previous declaration here: 1:1",
                         sema::error::DUPLICATE_TEST_NAME,
                         std::pair{0UZ, 47UZ}});
}

TEST_CASE("Illegal initializer targets") {
    const auto expected_diag = [](usize col) -> sema::diagnostic {
        return {"Only struct and union types may be used in initializer expressions; found 'i32'",
                sema::error::TYPE_MISMATCH,
                std::pair{0UZ, col}};
    };

    helpers::expect_diagnostics("i32{};", expected_diag(3));
    helpers::expect_diagnostics("const a: i32 = .{};", expected_diag(16));
}

TEST_CASE("Duplicate top-level symbols resolve without crashing") {
    helpers::expect_diagnostics(
        "pub const x = 5; pub const x = 6;",
        sema::diagnostic{"Redeclaration of symbol 'x'; previous declaration here: 1:11",
                         sema::error::IDENTIFIER_REDECLARATION,
                         std::pair{0UZ, 27UZ}});

    helpers::expect_diagnostics(
        "const X = i32; const X = i64;",
        sema::diagnostic{"Redeclaration of symbol 'X'; previous declaration here: 1:7",
                         sema::error::IDENTIFIER_REDECLARATION,
                         std::pair{0UZ, 21UZ}});
}

TEST_CASE("Dereferenced assignment using non-pointer fails") {
    helpers::expect_diagnostics(
        R"(
        pub const test_fn = fn(x: i32): void {
            let bad = *x;
        };
    )",
        sema::diagnostic{"Cannot dereference a value of type 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{2UZ, 22UZ}});
}

TEST_CASE("Mutable borrow of rvalue is rejected") {
    helpers::expect_diagnostics(
        "pub const test_fn = fn(): void { let p = &mut 42; };",
        sema::diagnostic{"Cannot take a mutable reference to a temporary value",
                         sema::error::ILLEGAL_RVALUE_CAPTURE,
                         std::pair{0UZ, 41UZ}});

    helpers::expect_diagnostics(
        "pub const test_fn = fn(): void { let p = ^mut 42; };",
        sema::diagnostic{"Cannot take a mutable pointer to a temporary value",
                         sema::error::ILLEGAL_RVALUE_CAPTURE,
                         std::pair{0UZ, 41UZ}});
}

TEST_CASE("Method requiring mutable self on rvalue is rejected") {
    helpers::expect_diagnostics(
        R"(
        const Counter = struct {
            val: i32,
            pub const inc = fn(&mut self): void { self.val += 1; };
        };
        pub const test_fn = fn(): void {
            (Counter{ .val = 0 }).inc();
        };
    )",
        sema::diagnostic{"Cannot call method requiring mutable 'self' on a temporary value",
                         sema::error::ILLEGAL_RVALUE_CAPTURE,
                         std::pair{6UZ, 20UZ}});
}

TEST_CASE("A module can't be given a type") {
    CHECK(helpers::raised(R"(import "other.gh" as o; const m: type = o;)",
                          sema::error::TYPE_MISMATCH,
                          {helpers::mock_file{.path = "other.gh", .source = "pub const y = 1;"}}));
}

TEST_CASE("A local function is bound only at its own signature") {
    CHECK(helpers::raised(R"(
        const g = fn(x: i32): i32 { return x; };
        const h = fn(): void { const f: fn(x: u8): u8 = g; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A module-level untyped `.{ ... }` needs a type once it is used") {
    CHECK(helpers::raised(
        "const x = .{ 1, 2 }; pub const main = fn(): i32 { const y: [2]i32 = x; return y[0]; };",
        sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
