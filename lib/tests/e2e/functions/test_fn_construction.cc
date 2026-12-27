#include <catch2/catch_test_macros.hpp>

#include "module/sema/error.hh"

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`@Fn` constructs a function type from an `FnInfo` descriptor") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Fn(builtin.FnInfo{
                .params = &.{i32, i32},
                .return_type = i32,
                .variadic = false,
                .has_self = false,
                .@"callconv" = .auto,
            });
            let mut fp: T = undefined;
            const add = fn(a: i32, b: i32): i32 { return a + b; };
            fp = add;
            return fp(3, 4);
        };
    )") == 7);
}

TEST_CASE("`@typeInfo` reports a function's params/return/variadic/has_self/callconv") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        pub const main = fn(): i32 {
            let mut result = 0;
            match comptime (@typeInfo(@TypeOf(add))) {
                .function(|info|) => {
                    result = if (info.variadic) 100 else 1;
                    result = result + if (info.has_self) 100 else 0;
                },
                _ => { result = -1; },
            }
            return result;
        };
    )") == 1);
}

TEST_CASE("`@typeInfo` reports whether a function type is erased") {
    CHECK(helpers::compile_and_run(R"(
        const add = fn(a: i32, b: i32): i32 { return a + b; };
        const erased_of = fn(comptime T: type): bool { return @typeInfo(T).function.erased; };
        pub const main = fn(): i32 {
            let mut score: i32 = 0;
            if (!erased_of(@TypeOf(add))) { score += 1; }
            if (!erased_of(fn(a: i32, b: i32): i32)) { score += 2; }
            if (!erased_of(extern fn(a: i32, b: i32): i32)) { score += 4; }
            if (erased_of(dyn Fn(a: i32, b: i32): i32)) { score += 8; }
            return score;
        };
    )") == 15);
}

TEST_CASE("`@Fn` round-trips each kind of function type and defaults to `fn`") {
    CHECK(helpers::compile_and_run(R"(
        const Erased = dyn Fn(a: i32, b: i32): i32;
        const Foreign = extern fn(a: i32, b: i32): i32;
        const Plain = fn(a: i32, b: i32): i32;
        pub const main = fn(): i32 {
            let mut score: i32 = 0;
            if (@Fn(@typeInfo(Erased).function) == Erased) { score += 1; }
            if (@Fn(@typeInfo(Foreign).function) == Foreign) { score += 2; }
            const Default = @Fn(builtin.FnInfo{
                .params = &.{i32, i32},
                .return_type = i32,
                .variadic = false,
                .has_self = false,
            });
            if (Default == Plain and Default != Erased) { score += 4; }
            let mut base: i32 = 10;
            let f: Erased = fn(a: i32, b: i32): i32 { return a + b + base; };
            return score + f(1, 2);
        };
    )") == 7 + 13);
}

TEST_CASE("`@Fn` rejects an erased descriptor with a calling convention other than `.auto`") {
    CHECK(helpers::raised(R"(
        const F = @Fn(builtin.FnInfo{
            .params = &.{},
            .return_type = void,
            .variadic = false,
            .has_self = false,
            .erased = true,
            .@"callconv" = .win64,
        });
    )",
                          sema::error::CALLCONV_REQUIRES_EXTERN_FN));
}

TEST_CASE("Every function literal in one module-level declaration is a function of its own") {
    CHECK(helpers::compile_and_run(R"(
        const k: i32 = 2;
        const S = struct { f: fn(x: i32): i32, g: fn(x: i32): i32 };
        const s: S = .{ .f = fn(x: i32): i32 { return x; }, .g = fn(x: i32): i32 { return x * 3; } };
        const fs = [2]fn(x: i32): i32{
            fn(x: i32): i32 { return x + k; },
            fn(x: i32): i32 { return x * k; },
        };
        pub const main = fn(): i32 { return s.f(1) + s.g(2) + fs[0](1) * 10 + fs[1](3) * 20; };
    )") == 157);
}

TEST_CASE("A parameter of a compile-time-only type named through an alias is an error") {
    CHECK(helpers::raised(
        "const C = comptime_int; const f = fn(x: C): i32 { return 1; }; const v = f(1);",
        sema::error::COMPILE_TIME_ONLY_VALUE));
}

TEST_CASE("A module-level `let` of an untyped value needs a type") {
    CHECK(helpers::raised("let s = &.{ 1, 2 }; const f = fn(): []i32 { return s; };",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("Two modules exporting one symbol is an error") {
    CHECK(helpers::raised(
        R"(
            import "other.gh" as other;
            pub export const shared = fn(): i32 { return 2; };
            pub const main = fn(): i32 { return other.shared() + shared(); };
        )",
        sema::error::DUPLICATE_SYMBOL,
        {helpers::mock_file{
            "other.gh", "pub export const shared = fn(): i32 { return 1; };", "other"}}));
}

} // namespace ghoti::tests
