#include <catch2/catch_test_macros.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a C-variadic ghoti function reads every variadic slot in order") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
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
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
            @cVaStart(ap);
            let mut total: i32 = 0;
            let mut i: i32 = 0;
            while (i < n) : (i += 1) { total += @cVaArg(ap, i32); }
            @cVaEnd(ap);
            return total;
        };

        const sum_floats = fn(n: i32, ...): i32 {
            let mut list: builtin.VaList = undefined;
            let ap = ^mut list;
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

TEST_CASE("A va_list is handed on as 'c_va_list', the way C passes one") {
    CHECK(helpers::compile_and_run(R"(
        // What C's `vsum(int n, va_list ap)` is, reading through the list it was given
        const vsum = fn(n: c_int, ap: c_va_list) callconv(.c): c_int {
            let mut given = ap;
            let list: ^mut builtin.VaList =
                if comptime (c_va_list == ^mut builtin.VaList) given else ^mut given;
            let mut total: c_int = 0;
            let mut i: c_int = 0;
            while (i < n) : (i += 1) { total += @cVaArg(list, c_int); }
            return total;
        };

        const sum = fn(n: c_int, ...): c_int {
            let mut list: builtin.VaList = undefined;
            @cVaStart(^mut list);
            let total = vsum(n, if comptime (c_va_list == ^mut builtin.VaList) ^mut list else list);
            @cVaEnd(^mut list);
            return total;
        };

        pub const main = fn(): i32 { return sum(4, 1, 2, 3, 36); };
    )") == 42);
}

TEST_CASE("The va builtins take only the target's va_list storage") {
    // Storage sized by hand was a guess at the target's `va_list`
    CHECK(helpers::raised(R"(
        const f = fn(n: i32, ...): void {
            let mut storage: [4]usize = undefined;
            @cVaStart(@ptrCast(^mut opaque, ^mut storage));
        };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const f = fn(ap: ^builtin.VaList, ...): i32 { return @cVaArg(ap, i32); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("C va builtins reject misuse instead of miscompiling") {
    CHECK(helpers::raised(R"(
        const f = fn(n: i32, ...): void { @cVaStart(n); };
    )",
                          sema::error::TYPE_MISMATCH));

    helpers::expect_compile_error(R"(
        const f = fn(n: i32): i32 {
            let mut list: builtin.VaList = undefined;
            @cVaStart(^mut list);
            return n;
        };
        pub const main = fn(): i32 { return f(1); };
    )");
}

} // namespace ghoti::tests
