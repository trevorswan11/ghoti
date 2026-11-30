#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("`@This()` in an impl body names the impl's target") {
    CHECK(helpers::compile_and_run(R"(
        const Get = interface { Out: type; pub const get = fn(&self): Out; };
        const S = struct { x: u32 };
        impl S {
            pub const Self = @This();
            pub const N = @sizeOf(@This());
            pub const twice = fn(a: @This()): u32 { return a.x * 2; };
        }
        impl Get for S {
            const Out = @This();
            pub const get = fn(&self): Out { return S{ .x = self.x }; };
        }
        pub const main = fn(): i32 {
            const s = S{ .x = 3 };
            const t: S.Self = s.get();
            return @intCast(i32, S.N + S.twice(t));
        };
    )") == 4 + 6);
}

TEST_CASE("`@This()` in a parameterized impl names each instance it applies to") {
    CHECK(helpers::compile_and_run(R"(
        const Get = interface { Out: type; pub const get = fn(&self): Out; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Get for Box(T) {
            const Out = @This();
            pub const get = fn(&self): Out { return .{ .v = self.v }; };
        }
        impl(T: type) Box(T) {
            pub const Me = @This();
            pub const width = fn(): usize { return @sizeOf(Me); };
        }
        pub const main = fn(): i32 {
            const b = Box(u16){ .v = 4 };
            const c = b.get();
            return @intCast(i32, c.v) + @intCast(i32, Box(u64).width());
        };
    )") == 4 + 8);
}

TEST_CASE("A parameterized impl's method reads a sibling constant of its own instance") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Box(T) {
            pub const N = @sizeOf(T);
            pub const width = fn(): usize { return N; };
            pub const id = fn(x: [N]u8): usize { return x.len; };
        }
        pub const main = fn(): i32 {
            return @intCast(i32, Box(u64).width() + Box(u16).width() + Box(u32).id(.{ 1, 2, 3, 4 }));
        };
    )") == 8 + 2 + 4);
}

} // namespace ghoti::tests
