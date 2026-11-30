#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

// Language decisions the discovery pass asked for, following Zig (#588, #591, #592)
namespace ghoti::tests {

TEST_CASE("A sentinel array coerces to the plain array of its elements (#588)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let a: [3]u8 = "abc"; return @as(i32, a[0]); };
    )") == 'a');
    CHECK(helpers::compile_and_run(R"(
        const f = fn(a: [3]u8): i32 { return @as(i32, a[2]); };
        pub const main = fn(): i32 { return f("abc"); };
    )") == 'c');
    // A runtime one too, whose first `N` elements are the plain array
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let s: [3:0]u8 = "abc";
            let mut t = s;
            t = t;
            let a: [3]u8 = t;
            return @as(i32, a[1]);
        };
    )") == 'b');
}

TEST_CASE("A sentinel slice reads its sentinel at its length, as an array does (#588)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let z: [:0]u8 = "hi";
            let mut i: usize = 2;
            i = i;
            return @as(i32, z[i]);
        };
    )") == 0);
}

TEST_CASE("A sentinel slice still checks past its sentinel (#588)", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let z: [:0]u8 = "hi";
            let mut i: usize = 3;
            i = i;
            return @as(i32, z[i]);
        };
    )") != 0);
}

TEST_CASE("`@implements` takes a value for its type (#591)") {
    CHECK(helpers::compile_and_run(R"(
        const I1 = interface { pub const f = fn(&self): i32; };
        const I2 = interface { pub const g = fn(&self): i32; };
        const A = struct { a: i32 };
        impl I1 for A { pub const f = fn(&self): i32 { return 1; }; }
        pub const main = fn(): i32 {
            let a = A{ .a = 1 };
            return if (@implements(a, I1) and !@implements(a, I2) and @implements(A, I1)) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("A module-level initializer slicing a mutable global is reported, not a crash (#592)") {
    CHECK(helpers::raised(R"(
        let mut arr = [3]mut i32{ 1, 2, 3 };
        let mut s: []mut i32 = arr[1..];
        pub const main = fn(): i32 { return s[0]; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
