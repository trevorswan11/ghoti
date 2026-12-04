#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("@instanceOf tells whether a type constructor made a type (#803)") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Pair = fn(comptime A: type, comptime B: type): type { return struct { a: A, b: B }; };
        const Alias = Box;
        pub const main = fn(): i32 {
            if comptime (!@instanceOf(Box(i32), Box) or !@instanceOf(Box(bool), Alias)) return 1;
            if comptime (@instanceOf(Pair(i32, i32), Box) or @instanceOf(i32, Box)) return 2;
            let b = Box(u8){ .v = 1 };
            if comptime (!@instanceOf(b, Box)) return 3;
            return 42;
        };
    )") == 42);
}

TEST_CASE("@instanceOf takes only a type constructor") {
    const auto run{helpers::analyze_rejected(R"(
        const plain = fn(x: i32): i32 { return x; };
        pub const main = fn(): i32 { return if comptime (@instanceOf(i32, plain)) 1 else 0; };
    )")};
    CHECK(run.codes() == std::vector{sema::error::TYPE_MISMATCH});
    CHECK(run.messages().front() ==
          "'@instanceOf' takes a type constructor: a function of `comptime` parameters returning "
          "`type`");
}

TEST_CASE("@instanceOf bounds a generic in a where condition") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const unbox = fn(comptime B: type, b: B): i32 where (@instanceOf(B, Box)) {
            return @intCast(b.v);
        };
        pub const main = fn(): i32 { return unbox(Box(u8), .{ .v = 42 }); };
    )") == 42);

    const auto run{helpers::analyze_rejected(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const unbox = fn(comptime B: type, b: B): i32 where (@instanceOf(B, Box)) { return 0; };
        pub const main = fn(): i32 { return unbox(i32, 1); };
    )")};
    CHECK(run.codes() == std::vector{sema::error::UNMET_BOUND});
}

TEST_CASE("a type constructor passes through a comptime parameter") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const apply = fn(comptime C: auto, comptime T: type): type { return C(T); };
        const made = fn(comptime T: type, comptime C: auto): bool { return @instanceOf(T, C); };
        pub const main = fn(): i32 {
            if comptime (apply(Box, u8) != Box(u8)) return 1;
            if comptime (!made(Box(i64), Box)) return 2;
            return 42;
        };
    )") == 42);
}

TEST_CASE("a function returning an Option(type) runs at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { pub const inner = T; }; };
        const boxed = fn(comptime T: type): builtin.Option(type) {
            if comptime (@instanceOf(T, Box)) return .{ .some = T.inner };
            return .empty;
        };
        pub const main = fn(): i32 {
            const hit = match comptime (boxed(Box(u16))) {
                .some => |I| I == u16,
                .none => false,
            };
            const miss = match comptime (boxed(u16)) {
                .some => false,
                .none => true,
            };
            return if (hit and miss) 42 else 1;
        };
    )") == 42);
}

} // namespace ghoti::tests
