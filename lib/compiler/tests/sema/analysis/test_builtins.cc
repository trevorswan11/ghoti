#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ostream.h>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("@memcpy rejects a non-contiguous or immutable destination") {
    helpers::expect_diagnostics(
        R"(const f = fn(d: []u8, s: []u8): void { @memcpy(d, s); };)",
        sema::diagnostic{"'@memcpy' cannot write through an immutable destination; use a `mut` "
                         "slice or array",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 47UZ}});

    helpers::expect_diagnostics(
        R"(const f = fn(d: []mut u8, s: []u16): void { @memcpy(d, s); };)",
        sema::diagnostic{"'@memcpy' requires matching element types; the destination holds 'u8' "
                         "but the source holds 'u16'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 55UZ}});
}

TEST_CASE("@panic, @assert and @verify take a runtime message") {
    const auto run{helpers::analyze_accepted(R"(
        pub const f = fn(m: []u8, c: bool): void {
            @assert(c, m);
            @verify(c, m);
            @panic(m);
        };
        pub const g = fn(comptime m: []u8, c: bool): void { @assert(c, m); };
    )")};
    CHECK(run.out().succeeded());
}

TEST_CASE("A builtin's message must be a []u8") {
    struct message_case {
        std::string_view source;
        std::string_view builtin_name;
    };
    const auto c{GENERATE(values<message_case>({
        {"pub const f = fn(m: i32): void { @panic(m); };", "@panic"},
        {"pub const f = fn(c: bool, m: i32): void { @assert(c, m); };", "@assert"},
        {"pub const f = fn(c: bool, m: i32): void { @verify(c, m); };", "@verify"},
    }))};
    CAPTURE(c.source);

    const auto run{helpers::analyze_rejected(c.source)};
    CHECK(run.codes() == std::vector{sema::error::MESSAGE_NOT_TEXT});
    CHECK(run.messages().front() ==
          fmt::format("'{}' expects a '[]u8' message; found 'i32'", c.builtin_name));
}

TEST_CASE("A failed compile-time assertion names a message folded at compile time") {
    const auto run{helpers::analyze_rejected(R"(
        const why = "N must be 4";
        const N = 3;
        comptime { @assert(N == 4, why); }
    )")};
    CHECK(run.codes() == std::vector{sema::error::STATIC_ASSERTION_FAILED});
    CHECK(run.messages().front() == "@assert failed at compile time: N must be 4");
}

TEST_CASE("@panic reached at compile time names its message") {
    const auto run{helpers::analyze_rejected(R"(
        const boom = fn(comptime why: []u8): i32 { @panic(why); };
        comptime { _ = boom("out of range"); }
    )")};
    REQUIRE_FALSE(run.messages().empty());
    CHECK(run.messages().front() ==
          "Reached `@panic` while evaluating at compile time: out of range");
}

TEST_CASE("Builtin function arity mismatch") {
    helpers::expect_diagnostics("const foo = @sizeOf();",
                                sema::diagnostic{"Builtin expects 1 arguments, found 0",
                                                 sema::error::ARITY_MISMATCH,
                                                 std::pair{0UZ, 12UZ}});
}

TEST_CASE("A type builtin's arguments are checked against its descriptor's fields") {
    helpers::expect_diagnostics(
        "const T = @Int(.unsigned);",
        sema::diagnostic{"'@Int' takes a descriptor or its 2 fields (signedness, bits) as "
                         "arguments, not 1",
                         sema::error::ARITY_MISMATCH,
                         std::pair{0UZ, 14UZ}});
    helpers::expect_diagnostics(
        "const T = @Pointer(u8, false, false, .empty, 1);",
        sema::diagnostic{"'@Pointer' takes a descriptor or its 1 to 4 fields (child, is_mut, "
                         "is_volatile, alignment) as arguments, not 5",
                         sema::error::ARITY_MISMATCH,
                         std::pair{0UZ, 18UZ}});
}

TEST_CASE("Const cast quick type checking") {
    helpers::expect_diagnostics(
        "const foo = @constCast(1);",
        sema::diagnostic{"Expected pointer, reference, slice, or array type; found 'comptime_int'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 23UZ}});
}

TEST_CASE("Other builtin quick type mismatch") {
    helpers::expect_diagnostics("const foo = @ptrFromInt(i32, 0xdeadbeefu64);",
                                sema::diagnostic{"Expected a pointer type; found 'i32'",
                                                 sema::error::TYPE_MISMATCH,
                                                 std::pair{0UZ, 24UZ}});

    helpers::expect_diagnostics(
        "const foo = @sliceFromPtr(1i32, 20UZ);",
        sema::diagnostic{"Expected a pointer-yielding expression; found 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 26UZ}});
}

TEST_CASE("Illegal @This usage") {
    helpers::expect_diagnostics(
        "@This();",
        sema::diagnostic{"@This() may only be used inside of structs, unions, and enums",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 5UZ}});
}

TEST_CASE("@setEvalRecursionLimit top-level placement produces error") {
    helpers::expect_diagnostics(
        "const bad = @setEvalRecursionLimit(50);",
        sema::diagnostic{"@setEvalRecursionLimit can only be used within a block or function scope",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 12UZ}});
}

TEST_CASE("@export rejects what it can't export") {
    helpers::expect_diagnostics(
        "let mut g: i32 = 1; @export(g, .{ .name = \"g\" });",
        sema::diagnostic{"'@export' expects a function declared with 'const', like "
                         "'@export(add, .{ .name = \"add\" })'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 28UZ}});
    helpers::expect_diagnostics(
        "const f = fn(): void {}; @export(f, .{ .name = \"\" });",
        sema::diagnostic{"An exported symbol name can't be empty or hold a zero byte",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 37UZ}});
}

TEST_CASE("@embed non-existent file produces sema error") {
    helpers::expect_diagnostics(
        R"(const data = @embed("/nonexistent/file/path/that/does/not/exist.txt");)",
        sema::diagnostic{
            "failed to read embedded file '/nonexistent/file/path/that/does/not/exist.txt'",
            sema::error::COMPTIME_EVALUATION_FAILED,
            std::pair{0UZ, 20UZ}});
}

TEST_CASE("@returnAddress builtin in sema") {

    SECTION("fails outside of a function") {
        helpers::expect_diagnostics(
            "const addr = @returnAddress();",
            sema::diagnostic{"@returnAddress() may only be used inside of a function",
                             sema::error::ILLEGAL_RETURN_ADDRESS_USAGE,
                             std::pair{0UZ, 27UZ}});
    }

    SECTION("fails with arguments") {
        helpers::expect_diagnostics(
            R"(pub const f = fn(): void {
                    _ = @returnAddress(42);
                };
            )",
            sema::diagnostic{"Builtin expects 0 arguments, found 1",
                             sema::error::ARITY_MISMATCH,
                             std::pair{1UZ, 24UZ}});
    }
}

TEST_CASE("Well-formed integer / float builtins resolve") {
    helpers::expect_accepted(R"(
        const f = fn(a: i32, b: i32): i32 { return @min(a, b) + @max(a, b); };
        const g = fn(a: f64, b: f64): f64 { return @min(a, b); };
        const h = fn(a: i32, b: i32): i32 {
            return @divTrunc(a, b) + @divFloor(a, b) + @divExact(a, b) + @rem(a, b) + @mod(a, b);
        };
        const k = fn(a: u32, b: u32): bool {
            let mut out: u32 = 0u32;
            return @addWithOverflow(a, b, &mut out);
        };
        const p = fn(a: u32, b: u32): bool {
            let mut out: u32 = 0u32;
            return @mulWithOverflow(a, b, ^mut out); // a `^mut T` pointer is also accepted
        };
    )");
}

TEST_CASE("@min / @max reject operands with no peer type") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: i32, b: u64): i32 {
    return @min(a, b);
};
)",
        sema::diagnostic{"'@min': no peer type for 'i32' and 'u64'; convert one with `@intCast`",
                         sema::error::NO_PEER_TYPE,
                         std::pair{2UZ, 16UZ}});
}

TEST_CASE("@divTrunc rejects floating-point operands") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: f64, b: f64): f64 {
    return @divTrunc(a, b);
};
)",
        sema::diagnostic{"'@divTrunc' expects two integer operands; found 'f64' and 'f64'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{2UZ, 21UZ}});
}

TEST_CASE("@addWithOverflow rejects a by-value result argument") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: i32, b: i32): bool {
    let mut out: i32 = 0;
    return @addWithOverflow(a, b, out);
};
)",
        sema::diagnostic{"'@addWithOverflow' expects its third argument to be a '&mut i32' result "
                         "reference; found 'i32'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{3UZ, 34UZ}});
}

TEST_CASE("Compile-time division / modulo by zero is an error") {
    helpers::expect_diagnostics(
        "const bad = @divTrunc(10, 0);",
        sema::diagnostic{"Division by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});

    helpers::expect_diagnostics(
        "const bad = @mod(10, 0);",
        sema::diagnostic{"Modulo by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 16UZ}});

    helpers::expect_diagnostics(
        "const bad = @divExact(10, 0);",
        sema::diagnostic{"Division by zero in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
}

TEST_CASE("Compile-time @divExact with a remainder is an error") {
    helpers::expect_diagnostics(
        "const bad = @divExact(-7, 2);",
        sema::diagnostic{"Exact division produced a remainder in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
    helpers::expect_diagnostics(
        "const bad = @divExact(7u8, 2u8);",
        sema::diagnostic{"Exact division produced a remainder in compile-time constant expression",
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         std::pair{0UZ, 21UZ}});
}

TEST_CASE("@divExact rejects floating-point operands") {
    helpers::expect_diagnostics(
        R"(
const foo = fn(a: f64, b: f64): f64 {
    return @divExact(a, b);
};
)",
        sema::diagnostic{"'@divExact' expects two integer operands; found 'f64' and 'f64'",
                         sema::error::OPERATOR_TYPE_MISMATCH,
                         std::pair{2UZ, 21UZ}});
}

TEST_CASE("@assert / @verify accept a runtime bool condition and an optional message") {
    helpers::expect_accepted(R"(
const use = fn(x: i32): void {
    @assert(x == 0);
    @assert(x == 0, "x should be zero");
    @verify(x > -1);
    @verify(x > -1, "x should be in range");
};
)");
}

TEST_CASE("a comptime-known-false @assert is a compile error") {
    CHECK(helpers::raised("const use = fn(): void { @assert(1 == 2); };",
                          sema::error::STATIC_ASSERTION_FAILED));
}

TEST_CASE("a comptime-known-false @verify is a compile error") {
    CHECK(helpers::raised("const use = fn(): void { @verify(false, \"nope\"); };",
                          sema::error::STATIC_ASSERTION_FAILED));
}

TEST_CASE("a comptime-known-true @assert / @verify raises nothing") {
    CHECK(helpers::resolver_error_codes(
              "const use = fn(): void { @assert(1 == 1); @verify(2 > 1); };")
              .empty());
}

TEST_CASE("@assert / @verify accept a bool or pointer condition") {
    helpers::expect_accepted(R"(
const use = fn(p: ^i32): void {
    @assert(p);
    @assert(p, "must be non-null");
    @verify(p);
    @verify(p, "must be non-null");
};
)");
}

TEST_CASE("@assert / @verify reject a non-bool, non-pointer condition") {
    CHECK(helpers::raised("const use = fn(x: f64): void { @assert(x); };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const use = fn(n: i32): void { @verify(n); };",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("@expect / @require accept a bool or a pointer condition (pointer means `!= null`)") {
    helpers::expect_accepted(R"(
test "conditions" {
    let mut x: i32 = 0;
    let p: ^i32 = ^x;
    @expect(x == 0);
    @require(x == 0, "x should be zero");
    @require(p != nullptr);
    @expect(p);              // contextually converted like `if (p)`
    @require(p, "must be non-null");
}
)");
}

TEST_CASE("@expect / @require still reject a non-bool, non-pointer condition") {
    CHECK(helpers::raised(R"(test "t" { let mut n: i32 = 1; @require(n, "nonzero"); })",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(test "t" { let mut n: i32 = 1; @expect(n); })",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("@assert / @verify reject the wrong argument count") {
    CHECK(helpers::raised("const use = fn(): void { @assert(); };", sema::error::ARITY_MISMATCH));
    CHECK(helpers::raised("const use = fn(x: i32): void { @verify(x > 0, \"a\", \"b\"); };",
                          sema::error::ARITY_MISMATCH));
}

TEST_CASE("A failing @assert in an arm a folded condition rules out is not an error") {
    helpers::expect_accepted(R"(
        const N = 2;
        comptime {
            if (N > 4) { @assert(N > 4); } else { @assert(N <= 4); }
        }
        const f = fn(comptime M: usize): usize {
            comptime {
                if (M > 4) { @assert(M > 4); } else { @assert(M <= 4); }
            }
            match (M) {
                2 => @assert(M == 2),
                _ => @assert(M != 2),
            }
            return M;
        };
        pub const main = fn(): i32 {
            if (N > 4) { @assert(N > 4); }
            let a = f(2);
            let b = f(8);
            return 0;
        };
    )");
}

TEST_CASE("A failing @assert in the live arm is still an error") {
    CHECK(helpers::raised(R"(
        const f = fn(comptime M: usize): usize {
            if (M > 4) { @assert(M < 4); }
            return M;
        };
        pub const main = fn(): i32 {
            let b = f(8);
            return 0;
        };
    )",
                          sema::error::STATIC_ASSERTION_FAILED));
    CHECK(helpers::raised(R"(
        const N = 2;
        pub const main = fn(): i32 {
            match (N) {
                2 => @assert(N == 3),
                _ => {},
            }
            return 0;
        };
    )",
                          sema::error::STATIC_ASSERTION_FAILED));
}

TEST_CASE("Every builtin rejects a call with the wrong number of arguments") {
    const std::string_view call{
        GENERATE("const n = @typeName(u8, u8);",
                 "const e = @embed();",
                 "const t = @tagName();",
                 "const x = @as(u8, 1, 2);",
                 "const i = @typeInfo(u8, u8);",
                 "const v = @Vector(4, i32, 1);",
                 "const r = @reduce(.add);",
                 "const a = @abs(1, 2);",
                 "const m = @min(1);",
                 "const s = @sqrt();",
                 "const f = fn(): void { @branchHint(); };",
                 "const f = fn(): void { @setRuntimeSafety(); };",
                 "const f = fn(x: ^mut u32): u32 { return @atomicLoad(u32, x); };",
                 "const f = fn(d: []mut u8): void { @memset(d); };",
                 "const f = fn(): void { @export(); };",
                 "test { @skip(\"a\", \"b\"); }",
                 "test { @expect(); }")};
    CHECK(helpers::raised(call, sema::error::ARITY_MISMATCH));
}

TEST_CASE("A builtin that takes one or two arguments says so") {
    helpers::expect_diagnostics("const x = @as(u8, 1, 2);",
                                sema::diagnostic{"Builtin expects 1 or 2 arguments, found 3",
                                                 sema::error::ARITY_MISMATCH,
                                                 std::pair{0UZ, 10UZ}});
}

TEST_CASE("Math and memory builtins reject operands of the wrong kind") {
    CHECK(helpers::raised("const b = @abs(true);", sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const f = fn(b: bool): bool { return @abs(b); };",
                          sema::error::TYPE_MISMATCH));
    CHECK(
        helpers::raised("const b = @mulAdd(bool, true, true, true);", sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const f = fn(): void { let mut x: i32 = 0; @memset(x, 0); };",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("@panic reached while evaluating at compile time is an error") {
    CHECK(helpers::raised(R"(const x = comptime { @panic("boom"); };)",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
