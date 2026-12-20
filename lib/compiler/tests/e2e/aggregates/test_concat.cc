#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("`++` concatenates two byte-string literals") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const combined = "ab" ++ "cde";
            if (combined[0] != 'a') { return 1; }
            if (combined[1] != 'b') { return 2; }
            if (combined[2] != 'c') { return 3; }
            if (combined[3] != 'd') { return 4; }
            if (combined[4] != 'e') { return 5; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`++` concatenates two comptime integer arrays") {
    CHECK(helpers::compile_and_run(R"(
        const a: [2]i32 = .{1, 2};
        const b: [3]i32 = .{3, 4, 5};
        pub const main = fn(): i32 {
            const combined = a ++ b;
            return combined[0] + combined[1] + combined[2] + combined[3] + combined[4];
        };
    )") == 15);
}

TEST_CASE("`++` chains left to right") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const combined = "a" ++ "b" ++ "c";
            if (combined[0] != 'a') { return 1; }
            if (combined[1] != 'b') { return 2; }
            if (combined[2] != 'c') { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`++` takes its sentinel from the right operand only") {
    CHECK(helpers::compile_and_run(R"(
        const plain: [2]u8 = .{1, 2};
        pub const main = fn(): i32 {
            const rhs_has_sentinel = plain ++ "cd";
            if (@bitSizeOf(@TypeOf(rhs_has_sentinel)) != @bitSizeOf([4:0]u8)) { return 1; }
            const rhs_has_none = "ab" ++ plain;
            if (@bitSizeOf(@TypeOf(rhs_has_none)) != @bitSizeOf([4]u8)) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`++` of a typed array with a sentineled string literal materializes every byte") {
    CHECK(helpers::compile_and_run(R"(
        const plain: [2]u8 = .{1, 2};
        pub const main = fn(): i32 {
            const combined = plain ++ "cd";
            if (combined[0] != 1) { return 1; }
            if (combined[1] != 2) { return 2; }
            if (combined[2] != 'c') { return 3; }
            if (combined[3] != 'd') { return 4; }
            if (combined[4] != 0) { return 5; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("`++` concatenates two function-local comptime array identifiers") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: [2]i32 = .{1, 2};
            const combined = a ++ a;
            return combined[0] + combined[1] + combined[2] + combined[3];
        };
    )") == 6);
}

TEST_CASE("Joined bytes coerce to a slice as a string literal does") {
    CHECK(helpers::compile_and_run(R"(
        const count = fn(s: []u8): usize { return s.len; };
        const bracket = fn(comptime inner: []u8): usize { return count("<" ++ inner ++ ">"); };
        pub const main = fn(): i32 {
            const joined = "ab" ++ "cd";
            let typed: []u8 = "x" ++ "y";
            let sentinel: [:0]u8 = "s" ++ "t";
            let c_string: ^u8 = "c" ++ "d";
            if (c_string[1] != 'd') { return 1; }
            let total = count(joined) + count("q" ++ "r") + bracket("z") + typed.len + sentinel.len;
            return @intCast(i32, total);
        };
    )") == 4 + 2 + 3 + 2 + 2);
}

TEST_CASE("Joined bytes copied into a `let mut` are a writable array") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut buf = "ab" ++ "cd";
            buf[0] = 'x';
            let view: []u8 = buf[..];
            return @intCast(i32, view[0] - 'x' + view.len);
        };
    )") == 4);
}

TEST_CASE("A module-level string `const` coerces to a slice, joined or not") {
    CHECK(helpers::compile_and_run(R"(
        const LIT = "abc";
        const JOINED = "ab" ++ "c";
        const count = fn(s: []u8): usize { return s.len; };
        const AT_COMPILE_TIME: usize = count("x" ++ JOINED) - count(LIT);
        pub const main = fn(): i32 {
            return @intCast(i32, count(LIT) + count(JOINED) * 10 + AT_COMPILE_TIME * 100);
        };
    )") == 3 + 30 + 100);
}

} // namespace ghoti::tests
