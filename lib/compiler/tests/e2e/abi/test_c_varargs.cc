#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a C-variadic ghoti function reads every variadic slot in order") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): i32 {
            let mut storage: [4]mut usize = undefined;
            let ap = @ptrCast(^mut opaque, ^mut storage);
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };

        pub const main = fn(): i32 {
            return sum(5, 1, 2, 4, 8, 16);
        };
    )") == 31);
}

TEST_CASE("variadic arguments undergo C's default argument promotions") {
    CHECK(helpers::compile_and_run(R"(
        const sum_ints = fn(n: i32, ...): i32 {
            let mut storage: [4]mut usize = undefined;
            let ap = @ptrCast(^mut opaque, ^mut storage);
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };

        const sum_floats = fn(n: i32, ...): i32 {
            let mut storage: [4]mut usize = undefined;
            let ap = @ptrCast(^mut opaque, ^mut storage);
            @cVaStart(ap);
            let mut total: f64 = 0.0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, f64); }
            @cVaEnd(ap);
            return @intFromFloat(i32, total);
        };

        pub const main = fn(): i32 {
            let ints = sum_ints(3, @as(u8, 200), @as(i8, -1), 3);
            let floats = sum_floats(2, @as(f32, 1.5), @as(f64, 2.5));
            return ints + floats;
        };
    )") == 206);
}

TEST_CASE("A C-variadic call is never folded at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): i1 { return 0; };
        pub const main = fn(): i32 {
            let x: i32 = sum(1, 2);
            return x + 3;
        };
    )") == 3);
}

TEST_CASE("C va builtins reject misuse instead of miscompiling") {
    CHECK(helpers::raised(R"(
        const f = fn(n: i32, ...): void { @cVaStart(n); };
    )",
                          sema::error::TYPE_MISMATCH));

    helpers::expect_compile_error(R"(
        const f = fn(n: i32): i32 {
            let mut storage: [4]mut usize = undefined;
            @cVaStart(@ptrCast(^mut opaque, ^mut storage));
            return n;
        };
        pub const main = fn(): i32 { return f(1); };
    )");
}

} // namespace ghoti::tests
