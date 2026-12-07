#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("An impl's interface arguments may name the impl's parameters") {
    CHECK(helpers::compile_and_run(R"(
        const Equivalent = fn(comptime K: type): type {
            return interface { pub const equivalent = fn(&self, key: &K): bool; };
        };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Equivalent(T) for Box(T) {
            pub const equivalent = fn(&self, key: &T): bool { return self.v == *key; };
        }
        comptime {
            if (!@implements(Box(u32), Equivalent(u32))) @compileError("missing instance");
            if (@implements(Box(u32), Equivalent(u64))) @compileError("wrong instance");
        }
        const find = fn(comptime K: type, q: &auto, k: &K): bool where @TypeOf(*q): Equivalent(K) {
            return q.equivalent(k);
        };
        pub const main = fn(): i32 {
            let b: Box(u32) = .{ .v = 3 };
            let three: u32 = 3;
            let four: u32 = 4;
            return @intFromBool(find(u32, &b, &three)) * 10 + @intFromBool(find(u32, &b, &four));
        };
    )") == 10);
}

TEST_CASE("A blanket impl applies to every type its `where` clause admits") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl(T: type) Size for T where T: builtin.Equatable {
            pub const size = fn(&self): usize { return @sizeOf(T); };
        }
        const S = struct { a: u64 };
        comptime {
            if (!@implements(u16, Size)) @compileError("primitive missed");
            if (!@implements([]u8, Size)) @compileError("slice missed");
            if (@implements(f32, Size)) @compileError("non-Equatable admitted");
            if (@implements(S, Size)) @compileError("non-Equatable struct admitted");
        }
        pub const main = fn(): i32 {
            let x: u16 = 1;
            let s: []u8 = "ab";
            return @intCast(i32, x.size() + s.size());
        };
    )") == 2 + 16);
}

TEST_CASE("A blanket impl of a parameterized interface covers its own type") {
    CHECK(helpers::compile_and_run(R"(
        const Equivalent = fn(comptime K: type): type {
            return interface { pub const equivalent = fn(&self, key: &K): bool; };
        };
        impl(K: type) Equivalent(K) for K where K: builtin.Equatable {
            pub const equivalent = fn(&self, key: &K): bool { return *self == *key; };
        }
        const Name = struct { s: []u8 };
        impl Equivalent(Name) for []u8 {
            pub const equivalent = fn(&self, key: &Name): bool { return *self == key.s; };
        }
        const has = fn(comptime K: type, keys: []K, q: &auto): bool where @TypeOf(*q): Equivalent(K) {
            // `[]u8` has both `Equivalent([]u8)` and `Equivalent(Name)`, so the call names one
            for (keys) |k| { if (Equivalent(K).equivalent(q, &k)) return true; }
            return false;
        };
        pub const main = fn(): i32 {
            let xs: [3]u32 = .{ 1, 2, 3 };
            let two: u32 = 2;
            let names: [1]Name = .{ .{ .s = "ab" } };
            let q: []u8 = "ab";
            return @intFromBool(has(u32, xs[0..], &two)) * 10 + @intFromBool(has(Name, names[0..], &q));
        };
    )") == 11);

    CHECK(helpers::raised(R"(
        const Equivalent = fn(comptime K: type): type {
            return interface { pub const equivalent = fn(&self, key: &K): bool; };
        };
        impl(K: type) Equivalent(K) for K where K: builtin.Equatable {
            pub const equivalent = fn(&self, key: &K): bool { return *self == *key; };
        }
        const Name = struct { s: []u8 };
        impl Equivalent(Name) for []u8 {
            pub const equivalent = fn(&self, key: &Name): bool { return *self == key.s; };
        }
        pub const main = fn(): i32 { let q: []u8 = "ab"; let n: Name = .{ .s = "ab" }; return @intFromBool(q.equivalent(&n)); };
    )",
                          sema::error::AMBIGUOUS_METHOD));
}

TEST_CASE("An impl written for a type wins over a blanket impl of the same interface") {
    CHECK(helpers::compile_and_run(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        impl(T: type) Show for T { pub const show = fn(&self): i32 { return 1; }; }
        impl Show for u8 { pub const show = fn(&self): i32 { return 20; }; }
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        impl(T: type) Show for Box(T) { pub const show = fn(&self): i32 { return 100; }; }
        pub const main = fn(): i32 {
            let a: u8 = 0;
            let b: u16 = 0;
            let c: Box(i32) = .{ .v = 0 };
            return a.show() + b.show() + c.show();
        };
    )") == 121);
}

TEST_CASE("Two blanket impls of one interface for a type are `DUPLICATE_IMPL`") {
    CHECK(helpers::raised(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        impl(T: type) Show for T where T: builtin.Equatable { pub const show = fn(&self): i32 { return 1; }; }
        impl(T: type) Show for T { pub const show = fn(&self): i32 { return 2; }; }
        const f = fn(): i32 { let x: u8 = 0; return x.show(); };
    )",
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE("A blanket impl targets one `type` parameter and implements an interface") {
    CHECK(helpers::raised(R"(
        const Show = interface { pub const show = fn(&self): i32; };
        impl(T: type, U: type) Show for T { pub const show = fn(&self): i32 { return 1; }; }
        const f = fn(): i32 { let x: u8 = 0; return x.show(); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        impl(T: type) T { pub const show = fn(&self): i32 { return 1; }; }
        const f = fn(): i32 { let x: u8 = 0; return x.show(); };
    )",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
