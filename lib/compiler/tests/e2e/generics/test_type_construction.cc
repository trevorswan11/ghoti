#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`@Int` constructs an integer type from its signedness and width") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Int(.signed, 32);
            let mut a: T = 42;
            return a;
        };
    )") == 42);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Int(.unsigned, 8);
            let mut a: T = 200;
            return @intCast(i32, a);
        };
    )") == 200);
}

TEST_CASE("`@Float` constructs a floating-point type from its width") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Float(64);
            let mut b: T = 3.5;
            return if (b == 3.5) 1 else 0;
        };
    )") == 1);
}

TEST_CASE("`@Float` rejects a bit width with no matching floating-point type") {
    helpers::expect_compile_error(R"(
        pub const main = fn(): i32 {
            const T = @Float(24);
            let mut b: T = 0.0;
            return 0;
        };
    )");
}

TEST_CASE("`@Pointer` constructs a pointer type from its pointee") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Pointer(i32);
            let mut v: i32 = 7;
            let mut p: T = ^v;
            return *p;
        };
    )") == 7);
}

TEST_CASE("`@Reference` constructs a reference type from its referent") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Reference(i32, true);
            let mut w: i32 = 3;
            let mut r: T = &mut w;
            r = 11;
            return w;
        };
    )") == 11);
}

TEST_CASE("`@Slice` constructs a slice type from its element") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Slice(i32);
            let mut arr: [3]i32 = .{1, 2, 3};
            let mut s: T = arr[0..3];
            return @intCast(i32, s.len);
        };
    )") == 3);
}

TEST_CASE("`@Array` constructs an array type from its length and element") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const T = @Array(4, i32);
            let mut ar: T = .{9, 9, 9, 9};
            return ar[0];
        };
    )") == 9);
}

TEST_CASE("a type-building call in a function type names the type it builds") {
    CHECK(helpers::compile_and_run(R"(
        const g = fn(x: i32) callconv(.c): i32 { return x + 1; };
        pub const main = fn(): i32 {
            const f: extern fn(x: @Int(.signed, 32)): @Int(.signed, 32) = g;
            return f(41);
        };
    )") == 42);
}

TEST_CASE("Every type builtin still takes its whole descriptor") {
    CHECK(helpers::compile_and_run(R"(
        const PtrMut = ^mut i32;
        const Ref = &i32;
        const Bytes = [:0]u8;
        const Three = [3]u16;
        const Unary = fn(x: i32): i32;
        pub const main = fn(): i32 {
            const I = @Int(.{ .signedness = .unsigned, .bits = 12 });
            const F = @Float(.{ .bits = 32 });
            const P = @Pointer(.{ .child = i32, .is_mut = true });
            const R = @Reference(builtin.PointerInfo{ .child = i32 });
            const S = @Slice(.{ .child = u8, .sentinel = true });
            const A = @Array(.{ .child = u16, .len = 3 });
            const V = @Vector(.{ .len = 2, .child = i32 });
            const Fn = @Fn(.{ .params = &.{i32}, .return_type = i32 });
            const Copy = @Int(@typeInfo(u7).int);
            comptime @assert(I == u12 and F == f32 and P == PtrMut and R == Ref);
            comptime @assert(S == Bytes and A == Three and V == @Vector(2, i32) and Copy == u7);
            comptime @assert(Fn == Unary);
            return 0;
        };
    )") == 0);
}

TEST_CASE("Every type builtin takes its descriptor's fields as arguments") {
    CHECK(helpers::compile_and_run(R"(
        const Signed = fn(comptime n: u16): type { return @Int(.signed, n); };
        const Ptr = ^i32;
        const PtrMut = ^mut i32;
        const PtrAligned = ^align(4) u8;
        const RefMut = &mut i32;
        const Bytes = []u8;
        const Text = [:0]u8;
        const MutBytes = []mut u8;
        const Three = [3]u16;
        const Two = [2:0]u8;
        const Pred = fn(a: i32, b: i32): bool;
        pub const main = fn(): i32 {
            comptime @assert(@Int(.unsigned, 12) == u12 and Signed(40) == i40);
            comptime @assert(@Float(16) == f16);
            comptime @assert(@Pointer(i32) == Ptr and @Pointer(i32, true) == PtrMut);
            comptime @assert(@typeInfo(@Pointer(i32, true, true)).pointer.is_volatile);
            comptime @assert(@Pointer(u8, false, false, .some(4)) == PtrAligned);
            comptime @assert(@Reference(i32, true) == RefMut);
            comptime @assert(@Slice(u8) == Bytes and @Slice(u8, true) == Text);
            comptime @assert(@Slice(u8, false, true) == MutBytes);
            comptime @assert(@Array(3, u16) == Three and @Array(2, u8, true) == Two);
            comptime @assert(@Vector(4, f32) == @Vector(4, f32));
            comptime @assert(@Fn(&.{ i32, i32 }, bool) == Pred);
            const E = @Enum(u8, &.{ .{ .name = "a", .value = 1 }, .{ .name = "b", .value = 4 } });
            const S = @Struct(&.{ .{ .name = "x", .@"type" = i32 } });
            const U = @Union(&.{ .{ .name = "i", .@"type" = i32 }, .{ .name = "b", .@"type" = bool } }, true);
            let s: S = .{ .x = 3 };
            let u: U = .{ .i = 5 };
            const n = match (u) { .i(|i|) => i, .b => 0 };
            return s.x + n + @backingInt(E.b);
        };
    )") == 12);
}

TEST_CASE("a struct literal with a `type`-kind field constructs without crashing") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const desc = builtin.PointerInfo{ .child = i32, .is_mut = false, .is_volatile = false };
            return if (desc.is_mut) 1 else 0;
        };
    )") == 0);
}

TEST_CASE("An array's reflection has no `is_mut`, since its path decides it") {
    CHECK(helpers::compile_and_run(R"(
        const A = @Array(2, u8, false, true);
        comptime {
            const info = @typeInfo(A).array;
            @assert(info.len == 2 and info.child == u8 and !info.sentinel and info.is_volatile);
            @assert(@Array(2, u8) == [2]u8);
        }
        pub const main = fn(): i32 {
            let mut a: @Array(2, u8) = .{ 1, 2 };
            a[0] = 9;
            return @intCast(i32, a[0]);
        };
    )") == 9);
    helpers::expect_compile_error("comptime { _ = @typeInfo([3]u8).array.is_mut; }");
}

} // namespace ghoti::tests
