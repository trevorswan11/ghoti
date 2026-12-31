#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("`?` converts errors of different enums to `AnyError`") {
    CHECK(helpers::compile_and_run(R"(
        const IoErr = enum : u8 { not_found = 1, denied };
        const ParseErr = enum { empty, bad_digit };
        const read = fn(n: i32): builtin.Result(i32, IoErr) {
            if (n == 0) return .err(.denied);
            return .ok(n);
        };
        const parse = fn(n: i32): builtin.Result(i32, ParseErr) {
            if (n == 1) return .err(.bad_digit);
            return .ok(n);
        };
        const run = fn(n: i32): builtin.Result(i32, builtin.AnyError) {
            let a = read(n)?;
            return .ok(parse(a)?);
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

TEST_CASE("`AnyError.from` takes any enum, at run time and compile time") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum : i8 { low = -3, high = 4 };
        const K: builtin.AnyError = .from(E.high);
        let g: builtin.AnyError = .from(E.low);
        pub const main = fn(): i32 {
            let a: builtin.AnyError = .from(E.low);
            if (a != g or a == K) return 1;
            if (builtin.AnyError.from(E.high) != K) return 2;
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
            let leaf: builtin.AnyError = .from(A.a2);
            if (leaf.downcast(ABC).unwrap() != ABC.a2) return 1;
            let merged: builtin.AnyError = .from(ABC.b1);
            if (merged.downcast(B).unwrap() != .b1 or merged.downcast(AB).unwrap() != AB.b1) return 2;
            if (merged.is(A) or merged.is(C)) return 3;
            let other: builtin.AnyError = .from(C.c1);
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
            let a: builtin.AnyError = .from(A.y);
            let b: builtin.AnyError = .from(B.y);
            let c: builtin.AnyError = .from(A.y);
            if (a == b or a != c) return 1;
            return 0;
        };
    )") == 0);
}

TEST_CASE("`main` returning an `AnyError` exits with its tag value") {
    CHECK(helpers::compile_and_run(R"(
        const IoErr = enum : u8 { not_found = 1, denied };
        pub const main = fn(): builtin.Result(void, builtin.AnyError) {
            let r: builtin.Result(void, IoErr) = .err(.denied);
            r?;
            return .ok;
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
            let e: builtin.AnyError = .from(Wide.b);
            return @truncate(i32, e.value);
        };
    )")};
    CHECK(wide.has_code(sema::error::COMPILE_ERROR_REACHED));

    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 { let e: builtin.AnyError = 5; _ = e; return 0; };
    )",
                          sema::error::TYPE_MISMATCH));

    const auto residual{helpers::type_check_diags(R"(
        const f = fn(): builtin.Result(void, builtin.AnyError) {
            let r: builtin.Result(void, i32) = .err(3);
            r?;
            return .ok;
        };
        pub const main = fn(): i32 { _ = f(); return 0; };
    )")};
    CHECK(residual.has_code(sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
}

TEST_CASE("An enum no longer becomes an `AnyError` unseen (#1709)") {
    const std::string_view made{
        GENERATE("let e: builtin.AnyError = E.low; _ = e;",
                 "let r: builtin.Result(void, builtin.AnyError) = .err(E.low); _ = r;")};
    CAPTURE(made);
    CHECK(helpers::raised(
        fmt::format("const E = enum {{ low }}; pub const main = fn(): i32 {{ {} return 0; }};",
                    made),
        sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
