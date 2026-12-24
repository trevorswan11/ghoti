#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view size_interface{R"(
    const Size = interface { pub const size = fn(&self): usize; };
    impl(s: builtin.Signedness, n: u16) Size for @Int(s, n) {
        pub const size = fn(&self): usize { return n; };
    }
    impl(T: type) Size for []T where T: Size {
        pub const size = fn(&self): usize {
            let mut sum: usize = 0;
            for (*self) |&x| { sum += x.size(); }
            return sum;
        };
    }
    impl(T: type, n: usize) Size for [n]T where T: Size {
        pub const size = fn(&self): usize { return n * 10; };
    }
    impl(T: type) Size for ^T where T: Size { pub const size = fn(&self): usize { return 7; }; }
    const total = fn(x: auto): usize where @TypeOf(x): Size { return x.size(); };
)"};

[[nodiscard]] auto run_size(std::string_view main_body) -> i64 {
    return helpers::compile_and_run(std::string{size_interface} + "pub const main = fn(): i32 {" +
                                    std::string{main_body} + "};");
}

} // namespace

TEST_CASE("an `@Int` impl target covers every integer width") {
    CHECK(run_size("const a: u7 = 1; return @intCast(total(a));") == 7);
    CHECK(run_size("return @intCast(total(@as(i200, 3)));") == 200);
    CHECK(run_size("const a: u1 = 0; return @intCast(a.size());") == 1);
}

TEST_CASE("an `@Int` impl target can name its descriptor whole") {
    CHECK(helpers::compile_and_run(R"(
        const Width = interface { pub const width = fn(&self): usize; };
        impl(s: builtin.Signedness, n: u16) Width for @Int(.{ .signedness = s, .bits = n }) {
            pub const width = fn(&self): usize { return if (s == .signed) n + 100 else n; };
        }
        pub const main = fn(): i32 {
            const a: i9 = 0;
            const b: u3 = 0;
            return @intCast(a.width() + b.width());
        };
    )") == 112);
}

TEST_CASE("a `@Float` impl target covers every float width") {
    CHECK(helpers::compile_and_run(R"(
        const Width = interface { pub const width = fn(&self): usize; };
        impl(n: u16) Width for @Float(n) { pub const width = fn(&self): usize { return n; }; }
        pub const main = fn(): i32 {
            const h: f16 = 0;
            const d: f64 = 0;
            return @intCast(h.width() + d.width() + @as(f80, 0).width());
        };
    )") == 160);
}

TEST_CASE("a `@Vector` impl target binds its length and lanes") {
    CHECK(helpers::compile_and_run(R"(
        const Lanes = interface { pub const lanes = fn(&self): usize; };
        impl(n: u32, T: type) Lanes for @Vector(n, T) where T: Lanes {
            pub const lanes = fn(&self): usize { return n * 10 + self[0].lanes(); };
        }
        impl Lanes for i32 { pub const lanes = fn(&self): usize { return @intCast(*self); }; }
        pub const main = fn(): i32 {
            const v: @Vector(4, i32) = .{ 3, 0, 0, 0 };
            if (@implements(@Vector(2, f32), Lanes)) return 1;
            return @intCast(v.lanes());
        };
    )") == 43);
}

TEST_CASE("`@Array`, `@Slice` and `@Pointer` impl targets match as their syntax does") {
    CHECK(helpers::compile_and_run(R"(
        const Shape = interface { pub const shape = fn(&self): usize; };
        impl(n: usize, T: type) Shape for @Array(n, T) {
            pub const shape = fn(&self): usize { return n; };
        }
        impl(T: type) Shape for @Slice(.{ .child = T }) {
            pub const shape = fn(&self): usize { return 100; };
        }
        // `is_mut` binds a `bool` the syntax can't spell
        impl(T: type, m: bool) Shape for @Pointer(T, m) {
            pub const shape = fn(&self): usize { return if (m) 2000 else 1000; };
        }
        pub const main = fn(): i32 {
            const a = [3]u8{ 1, 2, 3 };
            const s: []u8 = a[..];
            let mut x: u8 = 0;
            let p: ^u8 = ^x;
            let q: ^mut u8 = ^mut x;
            return @intCast((a.shape() + s.shape() + p.shape() + q.shape()) % 256);
        };
    )") == (3 + 100 + 1'000 + 2'000) % 256);
}

TEST_CASE("a slice impl target binds the element type") {
    CHECK(run_size("const xs: []u8 = &[_]u8{ 1, 2, 3 }; return @intCast(total(xs));") == 24);
    CHECK(run_size("const xs: []u8 = &[_]u8{ 1, 2 }; const n: [][]u8 = &[_][]u8{ xs, xs }; "
                   "return @intCast(n.size());") == 32);
}

TEST_CASE("a const impl target covers the `mut` and sentinel forms") {
    CHECK(run_size("let mut buf: [2]u16 = .{ 1, 2 }; let ms: []mut u16 = buf[0..]; "
                   "return @intCast(total(ms));") == 32);
    CHECK(run_size("const z: [:0]u8 = \"abc\"; return @intCast(z.size());") == 24);
}

TEST_CASE("an array impl target binds its length") {
    CHECK(run_size("return @intCast(total([_]u32{ 1, 2, 3 }));") == 30);
}

TEST_CASE("a pointer impl target binds its pointee, and a reference has its referent's impls") {
    CHECK(run_size("const b: u8 = 4; const p: ^u8 = ^b; return @intCast(p.size());") == 7);
    CHECK(run_size("const b: u16 = 4; return @intCast(total(&b));") == 16);
    CHECK(run_size("return if (@implements(^mut u8, Size) and !@implements(f32, Size) and "
                   "!@implements([]f32, Size)) 1 else 0;") == 1);
}

TEST_CASE("a `mut` impl target applies only to the `mut` form") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for u8 { pub const size = fn(&self): usize { return 1; }; }
        impl(T: type) Size for []mut T where T: Size {
            pub const size = fn(&self): usize { return 9; };
        }
        pub const main = fn(): i32 {
            let mut buf: [2]u8 = .{ 1, 2 };
            let ms: []mut u8 = buf[0..];
            if (!@implements([]mut u8, Size) or @implements([]u8, Size)) return 0;
            return @intCast(ms.size());
        };
    )") == 9);
}

TEST_CASE("a structural impl for one type wins over one for every slice") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for u8 { pub const size = fn(&self): usize { return 1; }; }
        impl(T: type) Size for []T where T: Size { pub const size = fn(&self): usize { return 1; }; }
        impl Size for []u8 { pub const size = fn(&self): usize { return 2; }; }
        pub const main = fn(): i32 { const xs: []u8 = &[_]u8{ 1 }; return @intCast(xs.size()); };
    )") == 2);
    // Two that cover the same types are reported where they're written
    CHECK(helpers::raised(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl(T: type) Size for []T { pub const size = fn(&self): usize { return 1; }; }
        impl(U: type) Size for []U { pub const size = fn(&self): usize { return 2; }; }
    )",
                          sema::error::DUPLICATE_IMPL));
}

TEST_CASE("a structural impl target follows the orphan rule") {
    CHECK(helpers::raised(R"(
        impl(T: type) []T { pub const size = fn(&self): usize { return 1; }; }
        pub const main = fn(): i32 { const xs: []u8 = &[_]u8{ 1 }; return @intCast(xs.size()); };
    )",
                          sema::error::ORPHAN_IMPL));
}

TEST_CASE("a parameterized impl target of another shape is reported") {
    CHECK(helpers::raised(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl(T: type) Size for @Struct(T) { pub const size = fn(&self): usize { return 1; }; }
        pub const main = fn(): i32 { return if (@implements(u8, Size)) 1 else 0; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("each parameterized impl target of another shape is reported, `@Fn` too (#1022)") {
    const auto         found{helpers::analysis_diagnostics(R"(
const Size = interface { pub const size = fn(&self): usize; };
impl(T: type) Size for @Fn(&.{T}, void) { pub const size = fn(&self): usize { return 1; }; }
impl(T: type) Size for @Struct(T) { pub const size = fn(&self): usize { return 1; }; }
pub const main = fn(): i32 { return if (@implements(u8, Size)) 1 else 0; };
)")};
    std::vector<usize> lines;
    for (const auto& d : found.errors) {
        CHECK(d.get_error() == sema::error::TYPE_MISMATCH);
        REQUIRE(d.get_span());
        lines.emplace_back(d.get_span()->start.line + 1);
    }
    std::ranges::sort(lines);
    CHECK(lines == std::vector<usize>{3, 4});
}

TEST_CASE("an impl can't target a reference") {
    CHECK(helpers::raised(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for u8 { pub const size = fn(&self): usize { return 1; }; }
        impl(T: type) Size for &T where T: Size { pub const size = fn(&self): usize { return 2; }; }
        pub const main = fn(): i32 { return if (@implements(&u8, Size)) 1 else 0; };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for &u8 { pub const size = fn(&self): usize { return 2; }; }
        pub const main = fn(): i32 { return if (@implements(&u8, Size)) 1 else 0; };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("a reference passed through a generic parameter uses its referent's impl") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(&self): u64; };
        impl Size for bool { pub const size = fn(&self): u64 { return 3; }; }
        const by_ref = fn(v: &auto): u64 where @TypeOf(*v): Size { return v.size(); };
        const by_value = fn(x: auto): u64 where @TypeOf(x): Size { return x.size(); };
        pub const main = fn(): i32 {
            const b = true;
            const r: &bool = &b;
            return @intCast(by_ref(&b) * 10 + by_value(r));
        };
    )") == 33);
}

TEST_CASE("a method of a pointer type takes the pointer's own address") {
    CHECK(helpers::compile_and_run(R"(
        const Addr = interface { pub const addr = fn(&self): usize; };
        impl(T: type) Addr for ^T {
            pub const addr = fn(&self): usize { return @intFromPtr(*self); };
        }
        pub const main = fn(): i32 {
            let x: u32 = 1;
            let p: ^u32 = ^x;
            return if (p.addr() == @intFromPtr(p)) 1 else 2;
        };
    )") == 1);
}

TEST_CASE("plain impls on two primitives in one module get their own symbols") {
    CHECK(helpers::compile_and_run(R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for u8 { pub const size = fn(&self): usize { return 1; }; }
        impl Size for bool { pub const size = fn(&self): usize { return 2; }; }
        pub const main = fn(): i32 {
            const a: u8 = 0;
            return @intCast(a.size() * 10 + true.size());
        };
    )") == 12);
}

TEST_CASE("an impl over a ctor nested in a slice binds through both") {
    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime T: type): type { return struct { val: T }; };
        const Get = interface { pub const get = fn(&self): i32; };
        impl(T: type) Get for []Box(T) {
            pub const get = fn(&self): i32 { return @intCast(self.len * @sizeOf(T)); };
        }
        pub const main = fn(): i32 {
            const items: []Box(u32) = &[_]Box(u32){ .{ .val = 1 }, .{ .val = 2 } };
            return items.get();
        };
    )") == 8);
}

TEST_CASE("a borrowed element of a builtin type has that type's impls") {
    constexpr std::string_view sized{R"(
        const Size = interface { pub const size = fn(&self): usize; };
        impl Size for u8 { pub const size = fn(&self): usize { return 8; }; }
        impl(n: u16) Size for @Float(n) { pub const size = fn(&self): usize { return n; }; }
        const total = fn(comptime T: type, xs: []T): usize where T: Size {
            let mut sum: usize = 0;
            for (xs) |&x| { sum += x.size(); }
            return sum;
        };
    )"};
    const auto                 run{[&](std::string_view main_body) {
        return helpers::compile_and_run(std::string{sized} + "pub const main = fn(): i32 {" +
                                        std::string{main_body} + "};");
    }};

    // One method instance serves the element however it is reached
    CHECK(run("const xs: []u8 = &[_]u8{ 1, 2 }; let mut sum: usize = 0; "
              "for (xs) |&x| { sum += x.size(); } return @intCast(sum + xs[0].size());") == 24);
    CHECK(run("let mut buf: [2]u8 = .{ 1, 2 }; let mut sum: usize = 0; "
              "for (buf[..]) |&mut x| { x += 1; sum += x.size(); } "
              "return @intCast(sum + buf[0]);") == 18);
    CHECK(run("const xs: []u8 = &[_]u8{ 1, 2, 3 }; return @intCast(total(u8, xs));") == 24);
    CHECK(run("const fs: []f32 = &[_]f32{ 1, 2 }; const one: f32 = 0; "
              "return @intCast(total(f32, fs) + one.size());") == 96);
}

} // namespace ghoti::tests
