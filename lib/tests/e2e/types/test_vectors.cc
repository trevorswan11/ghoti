#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("@Vector lays out as LLVM's vector type") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, f32);
        pub const main = fn(): i32 {
            comptime {
                @assert(@sizeOf(V) == 16);
                @assert(@alignOf(V) == 16);
                @assert(@sizeOf(@Vector(3, f32)) == 16);
                @assert(@sizeOf(@Vector(8, bool)) == 1);
                @assert(@sizeOf(@Vector(4, i7)) == 4);
                @assert(@sizeOf(@Vector(4, u64)) == 32);
                @assert(@typeInfo(V).vector.len == 4);
                @assert(@typeInfo(V).vector.child == f32);
                @assert(@Vector(4, f32) == V);
                @assert(@Vector(2 + 2, f32) == V);
            }
            return 42;
        };
    )") == 42);
}

TEST_CASE("Vector operators work per lane and broadcast a scalar") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, i32);
        pub const main = fn(): i32 {
            let a: V = .{ 1, 2, 3, 4 };
            let b: V = .{ 10, 20, 30, 40 };
            let c = (a + b) * 2;
            let d = 1 + c;
            return d[0] + d[3];
        };
    )") == 23 + 89);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: @Vector(4, f32) = .{ 1.5, 2.5, 3.5, 4.5 };
            let b = a * 2.0 - 1.0;
            let s: u16 = 3;
            let w: @Vector(4, u32) = @as(@Vector(4, u32), .{ 1, 2, 3, 4 }) + s;
            return if (b[0] == 2.0 and b[3] == 8.0 and w[0] == 4) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vector comparisons give bool vectors, which combine per lane") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let x: @Vector(4, i32) = .{ 1, 5, 3, 7 };
            let big = x > 2;
            let odd = x == .{ 1, 5, 0, 0 };
            let both = big and odd;
            let either = big or odd;
            let none = !either;
            return if (both[1] and !both[0] and either[0] and either[2] and !none[3]) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vector unary, bitwise, shift, wrapping, and saturating operators") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: @Vector(4, i32) = .{ 1, -2, 4, -8 };
            let n = -a;
            let m = ~a;
            let s = a << 2;
            let r = a >> .{ 0, 1, 2, 3 };
            let x = (a & 6) | (a ^ 1);
            let ok = n[1] == 2 and m[0] == -2 and s[2] == 16 and r[3] == -1 and x[0] == 0;
            return if (ok) 42; else 0;
        };
    )") == 42);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: @Vector(4, u8) = .{ 250, 10, 0, 1 };
            let w = a +% 10;
            let s = a +| 10;
            let neg = -%a;
            return if (w[0] == 4 and s[0] == 255 and s[1] == 20 and neg[3] == 255) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vector lanes are read and written by index") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            a[2] = 30;
            a[0] += 9;
            let mut i: usize = 3;
            a[i] *= 10;
            return a[0] + a[2] + a[i];
        };
    )") == 10 + 30 + 40);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut v: @Vector(8, bool) = undefined;
            let mut i: usize = 0;
            while (i < 8) : (i += 1) { v[i] = i % 2 == 0; }
            return if (v[0] and !v[1] and v[6]) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Arrays and vectors convert into each other by value") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let arr: [4]i32 = .{ 5, 6, 7, 8 };
            let v: @Vector(4, i32) = arr;
            let back: [4]i32 = v + 1;
            return back[0] + back[3];
        };
    )") == 6 + 9);
}

TEST_CASE("Vectors pass, return, and live in aggregates, pointers, and arrays") {
    CHECK(helpers::compile_and_run(R"(
        const F4 = @Vector(4, f32);
        const S = struct { v: F4, x: i32 };
        const twice = fn(v: F4): F4 { return v + v; };
        const bump = fn(p: ^mut F4): void { *p = *p * 2.0; };
        const pick = fn(c: bool, a: F4, b: F4): F4 { return if (c) a; else b; };
        pub const main = fn(): i32 {
            let mut v: F4 = .{ 1.0, 2.0, 3.0, 4.0 };
            bump(^mut v);
            let s: S = .{ .v = twice(v), .x = 3 };
            let mut arr: [2]F4 = .{ v, v };
            arr[1] = arr[0] + arr[1];
            let mut c = false;
            let ok = s.v[3] == 16.0 and @sizeOf(S) == 32 and arr[1][3] == 16.0 and
                     pick(c, v, s.v)[0] == 4.0;
            return if (ok) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vectors take every lane type") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let h: @Vector(4, f16) = .{ 1.5, 2.5, 3.5, 4.5 };
            let odd: @Vector(4, i7) = .{ 1, 2, 3, -4 };
            let wide: @Vector(2, u128) = .{ 1, 2 };
            let a: i32 = 7;
            let b: i32 = 9;
            let ptrs: @Vector(2, ^i32) = .{ ^a, ^b };
            let ok = (h + h)[0] == 3.0 and (odd * 2)[3] == -8 and
                     (wide << 100)[1] == (@as(u128, 2) << 100) and *ptrs[1] == 9;
            return if (ok) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vectors bit-cast to and from integers of their width") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let v: @Vector(4, u8) = .{ 1, 2, 3, 4 };
            let n = @bitCast(u32, v);
            let back = @bitCast(@Vector(4, u8), n);
            return if (n == 0x04030201 and back[2] == 3) 42; else 0;
        };
    )") == 42);
}

TEST_CASE("Vector operations fold at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const G: @Vector(4, i32) = .{ 7, 8, 9, 10 };
        pub const main = fn(): i32 {
            const k: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            const j = k * k + G;
            const m = -k;
            comptime {
                @assert(j[3] == 26);
                @assert(m[1] == -2);
                @assert((k > 2)[2]);
            }
            return G[1] + j[0];
        };
    )") == 8 + 8);
}

TEST_CASE("Vectors in generic signatures") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(comptime T: type, v: @Vector(4, T)): @Vector(4, T) { return v + v; };
        const first = fn(v: auto): i32 { return v[0]; };
        pub const main = fn(): i32 {
            let v: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            return twice(i32, v)[3] + first(v);
        };
    )") == 8 + 1);
}

TEST_CASE("@vectorLookup reads a byte table at runtime indices, and 0 past its end") {
    CHECK(helpers::compile_and_run(R"(
        const look = fn(comptime n: comptime_int, at: u8, past: u8): i32 {
            let mut table: @Vector(n, u8) = @splat(0);
            let mut indices: @Vector(n, u8) = @splat(0);
            for (0..n) |i| {
                table[i] = @intCast(u8, i * 3);
                indices[i] = @intCast(u8, n - 1 - i);
            }
            indices[0] = at;
            indices[1] = past;
            let got = @vectorLookup(table, indices);
            return @as(i32, got[0]) + @as(i32, got[1]) * 1000 + @as(i32, got[n - 1]) * 100000;
        };
        pub const main = fn(): i32 {
            // `got[n - 1]` reads lane 0, which is always 0
            if (look(8, 5, 8) != 15) return 1;
            if (look(16, 15, 16) != 45) return 2;
            if (look(16, 2, 200) != 6) return 3;
            if (look(32, 31, 32) != 93) return 4;
            if (look(64, 63, 255) != 189) return 5;
            return 42;
        };
    )") == 42);
}

TEST_CASE("Vector arithmetic checks every lane under runtime safety", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut a: @Vector(4, i32) = .{ 1, 2147483647, 1, 1 };
            let b = a + 1;
            return b[0];
        };
    )") != 2);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut d: @Vector(4, i32) = .{ 1, 1, 0, 1 };
            let b = @as(@Vector(4, i32), .{ 8, 8, 8, 8 }) / d;
            return b[0];
        };
    )") != 8);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let mut i: usize = 7;
            return a[i];
        };
    )") > 4);
}

TEST_CASE("@Vector rejects lanes and lengths it can't hold") {
    const auto lane{helpers::type_check_diags(
        "pub const f = fn(): void { let a: @Vector(4, f80) = undefined; };")};
    CHECK(lane.has_code(sema::error::TYPE_MISMATCH));

    const auto aggregate{helpers::type_check_diags(
        "pub const f = fn(): void { let a: @Vector(4, []u8) = undefined; };")};
    CHECK(aggregate.has_code(sema::error::TYPE_MISMATCH));

    const auto empty{helpers::type_check_diags(
        "pub const f = fn(): void { let a: @Vector(0, f32) = undefined; };")};
    CHECK(empty.has_code(sema::error::TYPE_MISMATCH));

    // A lane count makes the parameter it reads compile-time
    const auto unknown{helpers::type_check_diags(R"(
        const f = fn(n: usize): i32 { let a: @Vector(n, i32) = undefined; return a[0]; };
        pub const g = fn(): i32 { let mut k: usize = 4; k += 1; return f(k); };
    )")};
    CHECK(unknown.has_code(sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("Vector operators reject mismatched shapes and lanes") {
    const auto shapes{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let b: @Vector(2, i32) = .{ 1, 2 };
            let c = a + b;
        };
    )")};
    CHECK(shapes.has_code(sema::error::OPERATOR_TYPE_MISMATCH));

    const auto broadcast{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let c = a * 2.5;
        };
    )")};
    CHECK(broadcast.has_code(sema::error::OPERATOR_TYPE_MISMATCH));

    const auto logical{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let c = a and a;
        };
    )")};
    CHECK(logical.has_code(sema::error::OPERATOR_TYPE_MISMATCH));

    const auto shift{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let c = a << 40;
        };
    )")};
    CHECK(shift.has_code(sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("Vector lanes have no address, and a vector can't be sliced") {
    const auto address{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let p = ^a[0];
        };
    )")};
    CHECK(address.codes.front() == sema::error::ILLEGAL_VECTOR_LANE_ADDRESS);

    const auto slice{helpers::type_check_diags(R"(
        pub const f = fn(): void {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let s = a[0..2];
        };
    )")};
    CHECK(slice.has_code(sema::error::TYPE_MISMATCH));

    const auto bounds{helpers::type_check_diags(R"(
        pub const f = fn(): i32 {
            let a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            return a[4];
        };
    )")};
    CHECK(bounds.has_code(sema::error::SLICE_OUT_OF_BOUNDS));
}

TEST_CASE("Vector initializers take one value per lane") {
    const auto res{helpers::type_check_diags(
        "pub const f = fn(): void { let a: @Vector(4, i32) = .{ 1, 2, 3 }; };")};
    CHECK(res.has_code(sema::error::TYPE_MISMATCH));
}

TEST_CASE("A packed aggregate holds no vectors") {
    const auto res{helpers::type_check_diags("const P = packed struct { v: @Vector(4, u8) };")};
    CHECK(res.has_code(sema::error::ILLEGAL_PACKED_FIELD));
}

TEST_CASE("An extern signature takes only vectors with a C ABI") {
    const auto bad{helpers::type_check_diags("extern const f: fn(v: @Vector(3, f32)): void;")};
    CHECK(bad.codes.front() == sema::error::ILLEGAL_EXTERN_VECTOR);
    CHECK(bad.has_code(sema::error::ILLEGAL_EXTERN_VECTOR));

    const auto field{helpers::type_check_diags("const E = extern struct { v: @Vector(2, f32) };")};
    CHECK(field.codes.front() == sema::error::ILLEGAL_EXTERN_VECTOR);

    CHECK(helpers::type_check_diags("extern const g: fn(v: @Vector(4, f32)): @Vector(8, f32);")
              .codes.empty());
}

TEST_CASE("A signature's vector length can come from a compile-time parameter") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(comptime n: usize, v: @Vector(n, i32)): i32 { return v[0] + v[n - 1]; };
        const twice = fn(n: usize, v: @Vector(n, i32)): @Vector(n, i32) { return v * 2; };
        const widen = fn(comptime w: u16, x: u8): @Int(.unsigned, w) {
            return x;
        };
        pub const main = fn(): i32 {
            let v: @Vector(4, i32) = .{ 1, 2, 3, 4 };
            let w: u32 = widen(32, 7);
            return sum(4, v) + twice(4, v)[3] + @as(i32, @intCast(w));
        };
    )") == 5 + 8 + 7);

    CHECK(helpers::compile_and_run(R"(
        const Box = fn(comptime n: usize): type { return struct { items: [n]i32 }; };
        const last = fn(comptime n: usize, b: Box(n)): i32 { return b.items[n - 1]; };
        pub const main = fn(): i32 {
            let b: Box(3) = .{ .items = .{ 5, 6, 7 } };
            return last(3, b);
        };
    )") == 7);

    // An initializer builds the vector the earlier `comptime` argument sizes
    CHECK(helpers::compile_and_run(R"(
        const last = fn(comptime n: usize, v: @Vector(n, i32)): i32 { return v[n - 1]; };
        const twice = fn(comptime n: usize, v: @Vector(n, i32)): @Vector(n, i32) { return v * 2; };
        pub const main = fn(): i32 { return last(3, .{ 1, 2, 3 }) + twice(2, .{ 5, 6 })[1]; };
    )") == 3 + 12);

    const auto mismatch{helpers::type_check_diags(R"(
        const sum = fn(comptime n: usize, v: @Vector(n, i32)): i32 { return v[0]; };
        pub const f = fn(): i32 { let v: @Vector(2, i32) = .{ 1, 2 }; return sum(4, v); };
    )")};
    CHECK(mismatch.has_code(sema::error::TYPE_MISMATCH));

    // A `comptime` parameter before it still counts toward the argument's position
    const auto array_mismatch{helpers::type_check_diags(R"(
        const pick = fn(comptime n: usize, comptime k: usize, a: [n]i32, b: bool): i32 {
            return if (b) a[k]; else 0;
        };
        pub const f = fn(): i32 { let a: [3]i32 = .{ 1, 2, 3 }; return pick(3, 1, a, 7); };
    )")};
    CHECK(array_mismatch.has_code(sema::error::TYPE_MISMATCH));
    CHECK(array_mismatch.has_code(sema::error::TYPE_MISMATCH));
}

TEST_CASE("@splat fills an array, with an explicit type or the one it is used as") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32 = 4, b: bool = true };
        const known: [3]i32 = @splat(7);
        const structs: [2]S = @splat(.{});
        pub const main = fn(): i32 {
            let mut x: i32 = 5;
            x += 1;
            let filled: [100]i32 = @splat(x);
            let typed = @splat([4]u8, 9);
            let vec = @splat(@Vector(4, i32), x);
            let mut total: i32 = 0;
            for (filled) |v| { total += v; }
            if (total != 600) { return 1; }
            if (known[0] + known[2] != 14) { return 2; }
            if (structs[1].a != 4 or !structs[0].b) { return 3; }
            if (typed.len != 4 or typed[3] != 9) { return 4; }
            if (@reduce(.add, vec) != 24) { return 5; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@splat's operand takes the element type, so a nested @splat needs no type") {
    CHECK(helpers::compile_and_run(R"(
        const map_size = 256;
        const known: [2][2]u8 = @splat(@splat(9));
        pub const main = fn(): i32 {
            let mut map: [map_size][map_size]u8 = @splat(@splat(0));
            map[3][4] = 7;
            let typed: [2][3]u8 = @splat(@splat([3]u8, 1));
            let cube: [2][3][4]i16 = @splat(@splat(@splat(-2)));
            let n: u64 = 5;
            let casts: [3]u8 = @splat(@intCast(n));
            let lanes: [2]@Vector(4, f32) = @splat(@splat(1.5));
            let outer = @splat([2][2]i32, @splat(4));
            comptime @assert(known[1][1] == 9);
            if (map[3][4] != 7 or map[255][255] != 0 or typed[1][2] != 1) { return 1; }
            if (cube[1][2][3] != -2 or casts[2] != 5 or outer[1][0] != 4) { return 2; }
            if (lanes[1][3] != 1.5) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("@splat, @reduce, @shuffle, and @select work on lanes") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, i32);
        const sum = fn(v: V): i32 { return @reduce(.add, v); };
        pub const main = fn(): i32 {
            let mut x: i32 = 3;
            x += 0;
            let s: V = @splat(x);
            let a: V = .{ 1, 2, 3, 4 };
            let b: V = .{ 10, 20, 30, 40 };
            let sh = @shuffle(a, b, .{ 3, -1, 0, -4 });
            let rev = @shuffle(a, undefined, .{ 3, 2, 1, 0 });
            let pick = @select(a > 2, a, b);
            let clamp = @select(a > 2, 0, a);
            let f: @Vector(4, f32) = .{ 1.5, -2.0, 8.0, 0.5 };
            let ok = @reduce(.max, f) == 8.0 and @reduce(.min, f) == -2.0 and
                @reduce(.@"or", a == 3) and !@reduce(.@"and", a == 3);
            let total = sum(s) + sum(sh) + rev[0] + sum(pick) + sum(clamp);
            return if (ok) total; else 0;
        };
    )") == 12 + 55 + 4 + 37 + 3);
}

TEST_CASE("Lane builtins fold at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, i32);
        pub const main = fn(): i32 {
            comptime {
                const a: V = .{ 1, 2, 3, 4 };
                @assert(@reduce(.mul, a) == 24);
                @assert(@reduce(.xor, a) == 4);
                @assert(@reduce(.add, @as(@Vector(2, u8), .{ 200, 100 })) == 44);
                @assert(@shuffle(a, @as(V, .{ 5, 6, 7, 8 }), .{ 0, -2 })[1] == 6);
                @assert(@select(a > 2, a, @as(V, @splat(9)))[0] == 9);
                const t: @Vector(8, u8) = .{ 10, 11, 12, 13, 14, 15, 16, 17 };
                const looked = @vectorLookup(t, @as(@Vector(8, u8), .{ 7, 0, 8, 255, 1, 1, 2, 3 }));
                @assert(looked[0] == 17 and looked[1] == 10 and looked[2] == 0 and looked[3] == 0);
                const s: @Vector(3, f32) = @splat(1.5);
                @assert(@reduce(.add, s) == 4.5);
            }
            return 42;
        };
    )") == 42);
}

TEST_CASE("Masked loads and stores, gathers, and scatters touch only the lanes the mask picks") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, i32);
        pub const main = fn(): i32 {
            let mut buf: [6]i32 = .{ 1, 2, 3, 4, 5, 6 };
            let mask: @Vector(4, bool) = .{ true, true, false, true };
            let loaded = @maskedLoad(^buf[1], mask, @as(V, @splat(-1)));
            @maskedStore(^mut buf[2], @as(V, .{ 10, 20, 30, 40 }), mask);
            let ptrs: @Vector(2, ^mut i32) = .{ ^mut buf[0], ^mut buf[5] };
            let g = @gather(ptrs, @as(@Vector(2, bool), @splat(true)), @as(@Vector(2, i32), @splat(0)));
            @scatter(@as(@Vector(2, i32), .{ 7, 8 }), ptrs, .{ false, true });
            return @reduce(.add, loaded) + buf[2] + buf[3] + buf[4] + g[1] + buf[5] + buf[0];
        };
    )") == 9 + 10 + 20 + 5 + 40 + 8 + 1);
}

TEST_CASE("Lane builtins reject operands that don't fit") {
    const auto check{[](std::string_view body, std::string_view needle) {
        const auto diags{helpers::type_check_diags(
            fmt::format("pub const f = fn(): void {{ let a: @Vector(4, i32) = .{{ 1, 2, 3, 4 }}; "
                        "let fl: @Vector(4, f32) = @splat(1.0); {} }};",
                        body))};
        CHECK(diags.message_contains(needle));
    }};
    check("let s = @splat(1);", "'@splat': needs a vector or array result type");
    check("let r = @reduce(.@\"and\", fl);", "'.and' does not reduce 'f32' lanes");
    check("let s = @shuffle(a, a, .{ 0, 4 });", "selects lane 4 of '@Vector(4, i32)', which has 4");
    check("let s = @shuffle(a, fl, .{ 0, -1 });", "expects a vector of 'i32' lanes");
    check("let m: @Vector(2, bool) = .{ true, false }; let s = @select(m, a, a);",
          "the mask must be a '@Vector(4, bool)'");
    check("let x: i32 = 1; let p = ^x; @maskedStore(p, a, a == 1);", "points to constant memory");
    check("let b: [4]bool = .{ true, true, true, true }; "
          "let v = @maskedLoad(^b[0], a == 1, a == 1);",
          "a 'bool' lane has no memory form");
    check("let b: @Vector(4, u8) = @splat(0); let l = @vectorLookup(b, b);",
          "expects 8, 16, 32 or 64 lanes; found 4");
    check("let b: @Vector(8, i8) = @splat(0); let l = @vectorLookup(b, b);",
          "expects a '@Vector(N, u8)'; found '@Vector(8, i8)'");
    check("let t: @Vector(16, u8) = @splat(0); let i: @Vector(8, u8) = @splat(0); "
          "let l = @vectorLookup(t, i);",
          "expects as many lanes as the table, 16");
}

TEST_CASE("Math builtins work per lane and broadcast a scalar operand") {
    CHECK(helpers::compile_and_run(R"(
        const V = @Vector(4, i32);
        const F = @Vector(4, f32);
        pub const main = fn(): i32 {
            let mut k: i32 = 0;
            k += 1;
            let a: V = .{ -3, 8, 15, -1 } + k - 1;
            let f: F = .{ 4.0, 9.0, 2.25, 0.5 };
            let r = @sqrt(f);
            let s = @sin(@as(F, @splat(0.0)));
            let fl = @floor(@as(F, .{ 1.5, -1.5, 2.0, 0.1 }));
            let mn = @min(a, 0);
            let mx = @max(a, @as(V, @splat(5)));
            let ab = @abs(a);
            let pc = @popCount(@as(@Vector(4, u8), .{ 1, 3, 7, 255 }));
            let md = @mod(a, 4);
            let fm = @mulAdd(F, f, 2.0, 1.0);
            let .{ _, |ov| } = @addWithOverflow(a, @as(V, @splat(2147483647)));
            let ok = r[1] == 3.0 and s[0] == 0.0 and fl[1] == -2.0 and ov[1] and !ov[0] and
                fm[2] == 5.5;
            let total = @reduce(.add, mn) + @reduce(.add, mx) + @reduce(.add, ab) +
                @as(i32, @intCast(@reduce(.add, pc))) + @reduce(.add, md);
            return if (ok) total; else 0;
        };
    )") == -4 + 33 + 27 + 14 + 7);
}

TEST_CASE("Numeric casts convert every lane") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut k: i32 = 0;
            k += 1;
            let a: @Vector(4, i32) = .{ 257, 2, -3, 4 } * k;
            let wide: @Vector(4, i64) = @intCast(a);
            let narrow: @Vector(4, u8) = @truncate(a);
            let f: @Vector(4, f32) = @floatFromInt(a);
            let d: @Vector(4, f64) = @floatCast(f);
            let back: @Vector(4, i16) = @intFromFloat(d);
            let nz = @boolFromInt(a - 2);
            let bits: @Vector(4, u8) = @intFromBool(nz);
            let ok = wide[0] == 257 and narrow[0] == 1 and f[2] == -3.0 and back[3] == 4 and
                bits[1] == 0 and bits[0] == 1;
            return if (ok) 42; else 0;
        };
    )") == 42);

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            comptime {
                const v: @Vector(2, i32) = .{ 1, 300 };
                const w: @Vector(2, i64) = @intCast(v);
                const f: @Vector(2, f32) = @floatFromInt(v);
                @assert(w[1] == 300 and f[0] == 1.0);
                @assert(@reduce(.add, @min(v, 100)) == 101);
                @assert(@mulAdd(@Vector(2, f32), .{ 1.0, 2.0 }, 2.0, 1.0)[1] == 5.0);
            }
            return 42;
        };
    )") == 42);
}

TEST_CASE("Vector math and casts reject lanes that don't fit", "[.panic]") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut k: i32 = 300;
            k += 0;
            let v: @Vector(2, i32) = .{ 1, k };
            let n: @Vector(2, u8) = @intCast(v);
            return n[0];
        };
    )") != 1);
}

TEST_CASE("Vector math builtins check their lane types") {
    const auto check{[](std::string_view body, std::string_view needle) {
        const auto diags{helpers::type_check_diags(
            fmt::format("pub const f = fn(): void {{ let a: @Vector(4, i32) = .{{ 1, 2, 3, 4 }}; "
                        "let fl: @Vector(4, f32) = @splat(1.0); {} }};",
                        body))};
        CHECK(diags.message_contains(needle));
    }};
    check("let s = @sqrt(a);", "'@sqrt': expects float lanes");
    check("let m = @mod(fl, 2.0);", "'@mod': expects integer lanes");
    check("let m = @min(a, fl);", "expects a '@Vector(4, i32)'; found '@Vector(4, f32)'");
    check("let w: @Vector(2, i64) = @intCast(a);",
          "converts a vector to a vector of as many lanes");
    check("let w: @Vector(4, i32) = @floatFromInt(fl);",
          "can't convert 'f32' lanes to 'i32' lanes");
}

TEST_CASE("A generic instantiated with two vector types keeps one instance per type") {
    CHECK(helpers::compile_and_run(R"(
        const first = fn(comptime V: type, v: V): @typeInfo(V).vector.child { return v[0]; };
        pub const main = fn(): i32 {
            let a: @Vector(4, u8) = .{ 7, 0, 0, 0 };
            let b: @Vector(2, f32) = .{ 1.5, 0.0 };
            return if (first(@Vector(2, f32), b) == 1.5) @intCast(first(@Vector(4, u8), a)); else 0;
        };
    )") == 7);
}

TEST_CASE("Compile-time code writes the lanes of an undefined vector") {
    CHECK(helpers::compile_and_run(R"(
        const iota = fn(comptime V: type): V {
            let mut v: V = @splat(undefined);
            for (0..@typeInfo(V).vector.len) |i| { v[i] = @intCast(i); }
            return v;
        };
        pub const main = fn(): i32 {
            comptime {
                const v = iota(@Vector(4, u8));
                @assert(v[3] == 3);
            }
            return 42;
        };
    )") == 42);
}

TEST_CASE("A signature type built from an `auto` parameter's type waits for the instantiation") {
    CHECK(helpers::compile_and_run(R"(
        const Lanes = fn(comptime V: type): comptime_int { return @typeInfo(V).vector.len; };
        const bitmask = fn(v: auto): @Int(.unsigned, Lanes(@TypeOf(v))) {
            return @bitCast(v);
        };
        pub const main = fn(): i32 {
            let v: @Vector(4, i32) = .{ 5, -1, 7, 0 };
            let m = bitmask(v > 0);
            comptime { @assert(@TypeOf(m) == u4); }
            return @intCast(m);
        };
    )") == 0b0101);
}

TEST_CASE("A constant broadcast to vector lanes has to fit one") {
    const auto check{[](std::string_view body) {
        const auto diags{helpers::type_check_diags(fmt::format(
            "pub const f = fn(a: @Vector(2, u8), p: @Vector(2, bool)): @Vector(2, u8) {{ {} }};",
            body))};
        CHECK(diags.has_code(sema::error::LITERAL_OUT_OF_RANGE));
    }};
    check("return a + 300;");
    check("return @min(a, 300);");
    check("return @select(p, 300, a);");
    check("return @splat(256);");
    check("return a * (1 << 200);");
}

TEST_CASE("A compile-time vector's lanes are range-checked by @intCast") {
    const auto diags{helpers::type_check_diags(
        "pub const f = fn(): @Vector(2, u8) { return @intCast(@as(@Vector(2, i32), .{ 1, 300 "
        "})); };")};
    CHECK(diags.has_code(sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("@bitCast between a vector and another type needs as many bits") {
    const auto mismatch{helpers::type_check_diags(
        "pub const f = fn(a: @Vector(4, u8)): u16 { return @bitCast(a); };")};
    CHECK(mismatch.has_code(sema::error::TYPE_MISMATCH));
    const auto bools{helpers::type_check_diags(
        "pub const f = fn(a: @Vector(4, i8)): u4 { return @bitCast(a > @as(@Vector(4, i8), "
        "@splat(0))); };")};
    CHECK(bools.messages.empty());

    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let v: @Vector(4, u8) = .{ 1, 2, 3, 4 };
            let a: [4]u8 = @bitCast(v);
            let w: @Vector(2, u16) = @bitCast(v);
            return a[3] + @as(i32, @intCast(w[0] & 0xFF));
        };
    )") == 4 + 1);
}

TEST_CASE("@shuffle takes operands of different lengths") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a: @Vector(2, i32) = .{ 1, 2 };
            let b: @Vector(4, i32) = .{ 10, 20, 30, 40 };
            let s = @shuffle(a, b, .{ 1, -4, -1, 0 });
            let t = @shuffle(b, a, .{ 3, -2 });
            return s[0] + s[1] + s[2] + s[3] + t[0] + t[1];
        };
    )") == 2 + 40 + 10 + 1 + 40 + 2);
}

TEST_CASE("Lane builtins take values, not types") {
    const auto diags{
        helpers::type_check_diags("pub const f = fn(): @Vector(4, u8) { return @splat(u8); };")};
    CHECK(diags.has_code(sema::error::TYPE_MISMATCH));
}

TEST_CASE("A @Vector has at most 4096 lanes") {
    const auto diags{helpers::type_check_diags(
        "pub const f = fn(): void { let v: @Vector(4097, u8) = undefined; };")};
    CHECK(diags.has_code(sema::error::TYPE_MISMATCH));
}

TEST_CASE("An array parameter sized by a comptime parameter takes vector elements") {
    CHECK(helpers::compile_and_run(R"(
        const last = fn(comptime n: usize, a: [n]@Vector(n, u8)): u8 { return a[n - 1][n - 1]; };
        pub const main = fn(): i32 {
            let a: [2]@Vector(2, u8) = .{ .{ 1, 2 }, .{ 3, 4 } };
            return last(2, a);
        };
    )") == 4);
}

TEST_CASE("A vector initializer's values have to be the lane type") {
    const auto check{[](std::string_view init, std::string_view needle) {
        const auto diags{helpers::type_check_diags(fmt::format(
            "pub const f = fn(): void {{ let b: @Vector(2, i32) = .{{ {}, 20 }}; }};", init))};
        CHECK(diags.message_contains(needle));
    }};
    check("\"s\"", "Cannot assign '[1:0]u8' to 'i32'");
    check("1.5", "Cannot assign 'comptime_float' to 'i32'");
    check("true", "Cannot assign 'bool' to 'i32'");
}

} // namespace ghoti::tests
