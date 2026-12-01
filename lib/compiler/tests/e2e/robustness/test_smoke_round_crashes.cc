#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

// Crashes the fuzzer's first smoke rounds (#594) found; each must now be a clean diagnostic
namespace ghoti::tests {

TEST_CASE("A function literal in a top-level `comptime` block is reported, not an assert") {
    helpers::expect_compile_error(
        "comptime { fn(): i32; }\npub const main = fn(): i32 { return 0; };");
}

TEST_CASE("A capture outside a pattern AstGen recognizes is reported, not unreachable") {
    CHECK(helpers::raised(R"(
        const f = fn(): i32 { let .{ 0 = |x| } = 0; return 0; };
        pub const main = fn(): i32 { return f(); };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("Reading a binding an earlier error left without a place is reported, not an assert") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            let mut a = [0]0(){};
            _ = a;
            return 0;
        };
    )");
}

TEST_CASE("An array length that isn't a usize is reported, not an assert") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 { let arr = [undefined_length]i32{ 1 }; return arr[0]; };
    )");
}

TEST_CASE("An asm input of an empty type is reported, not a null operand") {
    CHECK(helpers::raised(R"(
        const f = fn(code: void): void {
            asm {
                template: "nop",
                inputs: ("{rdi}" = code),
                options: (volatile),
            };
        };
        pub const main = fn(): i32 { f({}); return 0; };
    )",
                          sema::error::ILLEGAL_INLINE_ASM));
}

TEST_CASE("`@cVaCopy` declares the intrinsic LLVM expects") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(ap: ^mut opaque, dest: ^mut opaque): void { @cVaCopy(dest, ap); };
        pub const main = fn(): i32 { _ = f; return 0; };
    )") == 0);
}

TEST_CASE("An untyped `undefined` passed to a runtime `auto` parameter compiles to nothing") {
    CHECK(helpers::compile_and_run(R"(
        const take = fn(val: auto): void { _ = val; };
        const g = fn(x: u32): u128 { take(undefined); return @as(u128, x); };
        pub const main = fn(): i32 { return @intCast(g(3)); };
    )") == 3);
}

TEST_CASE("`@cVaStart` in a top-level statement is reported, not an empty optional (#613)") {
    CHECK(helpers::raised(R"(
        let mut storage: [4]mut usize = undefined;
        @cVaStart(@ptrCast(^mut opaque, ^mut storage));
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("An `undefined` type argument is an error only where it's used, as in Zig (#614)") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(comptime T: type, x: i32): i32 { return x; };
        pub const main = fn(): i32 { return f(undefined, 1); };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        const M: type = undefined;
        const f = fn(comptime T: type, x: i32): i32 { return x; };
        pub const main = fn(): i32 { return f(M, 2); };
    )") == 2);
    CHECK(helpers::raised(R"(
        const f = fn(comptime T: type, x: i32): i32 { return x + @as(i32, @sizeOf(T)); };
        pub const main = fn(): i32 { return f(undefined, 1); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A signature type can't read a runtime parameter's value (#624)") {
    CHECK(helpers::raised(R"(
        const T = fn(i32: u0): void;
        pub const main = fn(): i32 { return match (T) { fn(n: i32): n => 1, _ => 0 }; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 { const F = fn(n: i32): n; _ = F; return 0; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised(R"(
        const f = fn(n: i32): n { return n; };
        pub const main = fn(): i32 { return f(1); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));

    // Its type alone is fine
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const F = fn(n: i32): @TypeOf(n);
            return match (F) { fn(a: i32): i32 => 1, _ => 0 };
        };
    )") == 1);
}

} // namespace ghoti::tests
