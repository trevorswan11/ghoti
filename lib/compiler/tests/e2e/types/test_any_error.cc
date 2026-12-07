#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`?` converts errors of different enums to `AnyError`") {
    CHECK(helpers::compile_and_run(R"(
        const IoErr = enum : u8 { not_found = 1, denied };
        const ParseErr = enum { empty, bad_digit };
        const read = fn(n: i32): builtin.Result(i32, IoErr) {
            if (n == 0) return .fail(.denied);
            return .of(n);
        };
        const parse = fn(n: i32): builtin.Result(i32, ParseErr) {
            if (n == 1) return .fail(.bad_digit);
            return .of(n);
        };
        const run = fn(n: i32): builtin.Result(i32, builtin.AnyError) {
            let a = read(n)?;
            return .of(parse(a)?);
        };
        pub const main = fn(): i32 {
            let io = run(0).unwrap_err();
            if (!io.is(IoErr) or io.is(ParseErr) or io.name() != "denied") return 1;
            if (io.type_name() != "IoErr") return 2;
            if (run(1).unwrap_err().downcast(ParseErr).unwrap() != .bad_digit) return 3;
            return run(5).unwrap();
        };
    )") == 5);
}

TEST_CASE("An enum converts to `AnyError` at a store, `@as` and compile time") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum : i8 { low = -3, high = 4 };
        const K: builtin.AnyError = E.high;
        let g: builtin.AnyError = E.low;
        pub const main = fn(): i32 {
            let a: builtin.AnyError = E.low;
            if (a != g or a == K) return 1;
            if (@as(builtin.AnyError, E.high) != K) return 2;
            if (a.downcast(E).unwrap() != .low or a.name() != "low") return 3;
            const ok = K.is(E);
            return if (ok) 0 else 4;
        };
    )") == 0);
}

TEST_CASE("`AnyError` downcasts through a merge in either direction by variant name") {
    CHECK(helpers::compile_and_run(R"(
        const A = enum { a1, a2 };
        const B = enum { b1 };
        const C = enum { c1 };
        const AB = A || B;
        const ABC = AB || C;
        pub const main = fn(): i32 {
            let leaf: builtin.AnyError = A.a2;
            if (leaf.downcast(ABC).unwrap() != ABC.a2) return 1;
            let merged: builtin.AnyError = ABC.b1;
            if (merged.downcast(B).unwrap() != .b1 or merged.downcast(AB).unwrap() != AB.b1) return 2;
            if (merged.is(A) or merged.is(C)) return 3;
            let other: builtin.AnyError = C.c1;
            if (other.is(AB)) return 4;
            return 0;
        };
    )") == 0);
}

TEST_CASE("`AnyError`s are equal when of the same enum and value") {
    CHECK(helpers::compile_and_run(R"(
        const A = enum { x, y };
        const B = enum { x, y };
        pub const main = fn(): i32 {
            let a: builtin.AnyError = A.y;
            let b: builtin.AnyError = B.y;
            let c: builtin.AnyError = A.y;
            if (a == b or a != c) return 1;
            return 0;
        };
    )") == 0);
}

TEST_CASE("`main` returning an `AnyError` exits with its tag value") {
    CHECK(helpers::compile_and_run(R"(
        const IoErr = enum : u8 { not_found = 1, denied };
        pub const main = fn(): builtin.Result(void, builtin.AnyError) {
            let r: builtin.Result(void, IoErr) = .fail(.denied);
            r?;
            return .done;
        };
    )") == 2);
}

TEST_CASE("`@typeInfo` lists the enums a merge was built from") {
    CHECK(helpers::compile_and_run(R"(
        const A = enum { a };
        const B = enum { b };
        const AB = A || B;
        pub const main = fn(): i32 {
            const sources = @typeInfo(AB).@"enum".merged_from;
            if (sources.len != 2 or sources[0] != A or sources[1] != B) return 1;
            return @typeInfo(A).@"enum".merged_from.len;
        };
    )") == 0);
}

TEST_CASE("Only an enum with a tag of at most 64 bits converts to `AnyError`") {
    const auto wide{helpers::type_check_diags(R"(
        const Wide = enum : u128 { a, b };
        pub const main = fn(): i32 {
            let e: builtin.AnyError = Wide.b;
            return @truncate(i32, e.value);
        };
    )")};
    CHECK(wide.message_contains("'Wide' has a tag wider than 64 bits"));

    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 { let e: builtin.AnyError = 5; _ = e; return 0; };
    )",
                          sema::error::TYPE_MISMATCH));

    const auto residual{helpers::type_check_diags(R"(
        const f = fn(): builtin.Result(void, builtin.AnyError) {
            let r: builtin.Result(void, i32) = .fail(3);
            r?;
            return .done;
        };
        pub const main = fn(): i32 { _ = f(); return 0; };
    )")};
    CHECK(residual.message_contains("only an enum's value converts to 'AnyError'"));
}

} // namespace ghoti::tests
