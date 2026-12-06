#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("an `extern fn(...): T` type annotation accepts its own `callconv(.x)`") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32) callconv(.c): i32 { return a + b; };
        pub const main = fn(): i32 {
            let mut fp: extern fn(a: i32, b: i32) callconv(.c): i32 = add;
            return fp(3, 4);
        };
    )") == 7);
}

TEST_CASE("an erased `fn(...): T` annotation rejects `callconv(.x)`") {
    CHECK(helpers::raised(R"(
        const add = fn(a: i32, b: i32) callconv(.c): i32 { return a + b; };
        const run = fn(): i32 {
            let mut fp: fn(a: i32, b: i32) callconv(.c): i32 = add;
            return fp(1, 2);
        };
    )",
                          sema::error::CALLCONV_REQUIRES_EXTERN_FN));
    CHECK(helpers::raised("const F = fn(a: i32) callconv(.c): i32;",
                          sema::error::CALLCONV_REQUIRES_EXTERN_FN));
}

TEST_CASE("an erased `fn(...): T` annotation with no `callconv` takes a plain function") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        pub const main = fn(): i32 {
            let mut fp: fn(a: i32, b: i32): i32 = add;
            return fp(3, 4);
        };
    )") == 7);
}

TEST_CASE("assigning a mismatched-callconv function is rejected") {
    helpers::expect_compile_error(R"(
        const add = fn(a: i32, b: i32) callconv(.win64): i32 { return a + b; };
        pub const main = fn(): i32 {
            let mut fp: extern fn(a: i32, b: i32) callconv(.c): i32 = add;
            return 0;
        };
    )");
}

TEST_CASE("a function names ghoti's own convention unless C may call it") {
    CHECK(helpers::compile_and_run(R"(
        const own = fn(x: i32): i32 { return x; };
        const written = fn(x: i32) callconv(.auto): i32 { return x; };
        const for_c = fn(x: i32) callconv(.c): i32 { return x; };
        export const exported = fn(x: i32): i32 { return x; };
        extern const puts: fn(s: ^u8): i32;
        extern const printf: fn(fmt: ^u8, ...): i32;
        const conv = fn(comptime T: type): builtin.CallConv {
            return @typeInfo(T).function.@"callconv";
        };
        pub const main = fn(): i32 {
            comptime @assert(conv(@TypeOf(own)) == .auto);
            comptime @assert(conv(@TypeOf(written)) == .auto);
            comptime @assert(conv(@TypeOf(for_c)) == .c);
            comptime @assert(conv(@TypeOf(exported)) == .c);
            comptime @assert(conv(@TypeOf(puts)) == .c);
            comptime @assert(conv(@TypeOf(printf)) == .c);
            comptime @assert(conv(extern fn(x: i32): i32) == .c);
            comptime @assert(conv(fn(x: i32): i32) == .auto);
            comptime @assert(conv(@Fn(&.{i32}, i32)) == .auto);
            return own(1) + written(2) + for_c(3) + exported(4);
        };
    )") == 10);
}

TEST_CASE("a ghoti function doesn't fit a C function pointer") {
    const auto found{helpers::type_check_diags(R"(
        const C = extern fn(x: i64): i64;
        const g = fn(x: i64): i64 { return x; };
        const take = fn(f: C): i64 { return f(1); };
        const run = fn(): i64 { return take(g); };
    )")};
    CHECK(found.message_contains("'fn(i64): i64' is not assignable to parameter type 'extern "
                                 "fn(i64): i64'"));
    CHECK(found.message_contains("it uses calling convention '.auto', not '.c'; declare the "
                                 "function with `callconv(.c)` to hand it to C"));
}

TEST_CASE("`@export` needs a function with a C-side convention") {
    CHECK(helpers::raised(R"(
        const f = fn(x: i32): i32 { return x; };
        comptime { @export(f, .{ .name = "f" }); }
    )",
                          sema::error::CALLCONV_MISMATCH));
    CHECK(helpers::compile_and_run(R"(
        const f = fn(x: i32) callconv(.c): i32 { return x; };
        comptime { @export(f, .{ .name = "exported_f" }); }
        pub const main = fn(): i32 { return f(7); };
    )") == 7);
}

TEST_CASE("an erased `fn` takes a function of any convention through its trampoline") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i64, b: i64, c: i64, d: i64 };
        const for_c = fn(p: P) callconv(.c): i64 { return p.a + p.d; };
        const own = fn(p: P): i64 { return p.b; };
        const apply = fn(f: fn(p: P): i64, p: P): i64 { return f(p); };
        pub const main = fn(): i32 {
            const p = P{ .a = 1, .b = 2, .c = 3, .d = 4 };
            const k: i64 = 10;
            const n = apply(for_c, p) * 10 + apply(own, p) + apply(fn(q: P): i64 { return q.c + k; }, p);
            return @intCast(n);
        };
    )") == 65);
}

} // namespace ghoti::tests
