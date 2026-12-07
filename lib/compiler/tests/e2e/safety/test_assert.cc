#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"

namespace ghoti::tests {

TEST_CASE("@assert and @verify pass silently when their condition holds at runtime") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 5;
            @assert(x == 5);
            @verify(x > 0, "x must be positive");
            return x + 37;
        };
    )") == 42);
}

TEST_CASE("a failing @verify aborts through the panic handler at runtime", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut x: i32 = 0;
            @verify(x > 0);
            return 0;
        };
    )") != 0);
}

TEST_CASE("@verify routes its message to the panic handler, which can observe it", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub let mut last_msg_len: usize = 0;
        pub weak const panic_handler = fn(msg: []u8, loc: builtin.SourceLocation): noreturn {
            _ = loc;
            last_msg_len = msg.len;
            @trap();
        };
        pub const main = fn(): i32 {
            let mut x: i32 = 0;
            @verify(x > 0, "nope");
            return @intCast(i32, last_msg_len);
        };
    )") != 0);
}

TEST_CASE("a comptime-true @assert / @verify emits no check") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            @assert(1 == 1);
            @verify(2 > 1, "always");
            return 42;
        };
    )") == 42);
}

TEST_CASE("@assert passes a runtime message to assert_handler") {
    CHECK(helpers::compile_and_run(R"(
        pub let mut seen: usize = 0;
        pub const assert_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen = msg.len;
        };
        const check = fn(x: i32, why: []u8): void { @assert(x > 0, why); };
        const check_comptime = fn(x: i32, comptime why: []u8): void { @assert(x > 0, why); };
        pub const main = fn(): i32 {
            check(1, "unused");
            check(-1, "eleven char");
            let first = seen;
            check_comptime(-1, "four");
            return @intCast(i32, first * 10 + seen);
        };
    )") == 114);
}

TEST_CASE("An assertion's runtime message is computed only when it fails") {
    CHECK(helpers::compile_and_run(R"(
        pub let mut built: i32 = 0;
        pub let mut seen: usize = 0;
        pub const assert_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen = msg.len;
        };
        const describe = fn(text: []u8): []u8 {
            built += 1;
            return text;
        };
        pub const main = fn(): i32 {
            let mut x: i32 = 3;
            @assert(x == 3, describe("never"));
            @verify(x == 3, describe("never"));
            @assert(x == 4, describe("fails"));
            return built * 10 + @intCast(i32, seen);
        };
    )") == 15);
}

TEST_CASE("Option and Result expect take a runtime message") {
    CHECK(helpers::compile_and_run(R"(
        const Option = builtin.Option;
        const Result = builtin.Result;
        const pick = fn(o: Option(i32), why: []u8): i32 { return o.expect(why); };
        const ok = fn(r: Result(i32, u8), why: []u8): i32 { return r.expect(why); };
        const err = fn(r: Result(i32, u8), why: []u8): u8 { return r.expect_err(why); };
        pub const main = fn(): i32 {
            let why: []u8 = "missing";
            return pick(.{ .some = 30 }, why) + ok(.{ .ok = 10 }, why) +
                @intCast(i32, err(.{ .err = 2 }, why));
        };
    )") == 42);
}

TEST_CASE("Assertions with pointer conditions coerce to boolean cleanly") {
    const auto exit_code{helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut val: i32 = 7;
            let p: ^i32 = ^val;
            @assert(p);
            @verify(p);
            return *p;
        };
    )")};
    CHECK(exit_code == 7);
}

} // namespace ghoti::tests
