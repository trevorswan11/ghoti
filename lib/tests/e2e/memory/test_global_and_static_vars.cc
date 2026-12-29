#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("module-scope `var` global: read and write through the bare name") {
    CHECK(helpers::compile_and_run(R"(
        let mut counter: i32 = 40;

        const bump = fn(): void { counter += 1; };

        pub const main = fn(): i32 {
            bump();
            bump();
            return counter;
        };
    )") == 42);
}

TEST_CASE("`var` static member of a struct via `Type.X` and `@This().X`") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            let mut count: i32 = 0;
            const inc = fn(): void { Counter.count += 1; };
            const value = fn(): i32 { return @This().count; };
        };

        pub const main = fn(): i32 {
            Counter.inc();
            Counter.inc();
            Counter.count += 40;
            return Counter.value();
        };
    )") == 42);
}

TEST_CASE("`var` static members of an enum and a union") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum {
            a, b, c,
            let mut hits: i32 = 0;
            const K = 10;
            const tick = fn(): void { E.hits += 1; };
        };
        const U = union(enum) {
            x: i32,
            let mut calls: i32 = 0;
            const bump = fn(): void { @This().calls += 2; };
        };

        pub const main = fn(): i32 {
            E.tick(); E.tick();
            U.bump();
            E.hits += 28;
            return E.hits + E.K + U.calls;  // 30 + 10 + 2
        };
    )") == 42);
}

TEST_CASE("bare sibling static-member access in a struct member body") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct {
            const K = 40;
            let mut count: i32 = 0;
            const use = fn(): i32 {
                count += 2;
                return K + count;
            };
        };

        pub const main = fn(): i32 { return S.use(); };
    )") == 42);
}

TEST_CASE("bare sibling static-member access in enum and union member bodies") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum {
            a, b,
            const K = 30;
            let mut n: i32 = 0;
            const go = fn(): i32 { n += 12; return K + n; };
        };
        const U = union(enum) {
            x: i32,
            const M = 10;
            let mut c: i32 = 0;
            const run = fn(): i32 { c += 2; return M + c; };
        };

        pub const main = fn(): i32 {
            return E.go() + U.run() - 12;  // 42 + 12 - 12
        };
    )") == 42);
}

TEST_CASE("`var` struct global keeps its initializer and is mutable field-by-field") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        let mut anchor: Point = Point{ .x = 40, .y = 2 };

        pub const main = fn(): i32 {
            let before = anchor.x + anchor.y;  // 42
            anchor.y = 100;
            anchor.x = anchor.x - 40;
            return before + anchor.x + (anchor.y - 100);
        };
    )") == 42);
}

TEST_CASE("`var` array global keeps its initializer and is mutable element-by-element") {
    CHECK(helpers::compile_and_run(R"(
        let mut grid: [3uz]i32 = [3uz]i32{7, 8, 9};

        pub const main = fn(): i32 {
            grid[0] = grid[1] + grid[2] + 25;  // 42
            return grid[0];
        };
    )") == 42);
}

TEST_CASE("`var` struct global with a function-pointer field") {
    CHECK(helpers::compile_and_run(R"(
        const inc = fn(n: i32): i32 { return n + 1; };
        const VT = struct { step: fn(n: i32): i32, bias: i32 };
        let mut table: VT = VT{ .step = inc, .bias = 5 };

        pub const main = fn(): i32 {
            return table.step(36) + table.bias;  // 37 + 5
        };
    )") == 42);
}

TEST_CASE("a static member holding a function pointer can be called") {
    CHECK(helpers::compile_and_run(R"(
        const g = fn(h: i32): i32 { return h + 1; };
        const S = struct { pub const open = ^g; };
        pub const main = fn(): i32 { return S.open(7); };
    )") == 8);
}

TEST_CASE("A `let mut` global pointing at another global holds that global's address") {
    CHECK(helpers::compile_and_run(R"(
        let mut a: i32 = 4;
        let mut p: ^mut i32 = ^mut a;
        pub const main = fn(): i32 {
            if (@intFromPtr(p) != @intFromPtr(^a) or *p != 4) { return 1; }
            *p = 9;
            return a - 9;
        };
    )") == 0);
    CHECK(helpers::compile_and_run(R"(
        let mut arr = [3]i32{ 1, 2, 3 };
        let mut pa: ^mut [3]i32 = ^mut arr;
        const S = struct {
            pub let mut x: i32 = 5;
            pub let mut px: ^mut i32 = ^mut x;
        };
        pub const main = fn(): i32 {
            (*pa)[1] = 20;
            *S.px = 7;
            return arr[1] + S.x;
        };
    )") == 27);
}

TEST_CASE("A module-level initializer slices a global array, viewing it (#592)") {
    CHECK(helpers::compile_and_run(R"(
        let mut arr = [4]i32{ 1, 2, 3, 4 };
        let mut s: []mut i32 = arr[1..=2];
        let t: []i32 = arr[..];
        const S = struct<'r> { v: []'r mut i32 };
        let mut w = S{ .v = arr[2..] };
        pub const main = fn(): i32 {
            s[0] = 20;
            w.v[1] = 40;
            return arr[1] + @as(i32, @intCast(s.len)) * 10 + t[3] + @as(i32, @intCast(t.len));
        };
    )") == 20 + 20 + 40 + 4);
    CHECK(helpers::compile_and_run(R"(
        const table = [_]i32{ 5, 6, 7 };
        let tail: []i32 = table[1..];
        pub const main = fn(): i32 { return tail[1] * 10 + @as(i32, @intCast(tail.len)); };
    )") == 72);
}

TEST_CASE("A module-level slice of a global array is bounds checked (#592)") {
    CHECK(helpers::raised(R"(
        let mut arr = [4]i32{ 1, 2, 3, 4 };
        let mut s: []mut i32 = arr[3..9];
        pub const main = fn(): i32 { return s[0]; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A module-level initializer addresses fields and elements inside globals (#592)") {
    CHECK(helpers::compile_and_run(R"(
        const G = struct { a: [3]i32, b: i32 };
        let mut g = G{ .a = [3]i32{ 1, 2, 3 }, .b = 4 };
        let mut arr = [3]i32{ 1, 2, 3 };
        let mut pe: ^mut i32 = ^mut arr[1];
        let mut pf: ^mut i32 = ^mut g.b;
        let mut s: []mut i32 = g.a[1..];
        pub const main = fn(): i32 {
            *pe = 20;
            *pf = 40;
            s[1] = 30;
            return arr[1] + g.b + g.a[2] + @as(i32, @intCast(s.len));
        };
    )") == 20 + 40 + 30 + 2);
    CHECK(helpers::compile_and_run(R"(
        const In = struct { x: i32, ys: [2]i32 };
        const Out = struct { pad: u8, in: In, list: [2]In };
        let mut o = Out{
            .pad = 1,
            .in = .{ .x = 5, .ys = [2]i32{ 6, 7 } },
            .list = .{ .{ .x = 8, .ys = [2]i32{ 9, 10 } }, .{ .x = 11, .ys = [2]i32{ 12, 13 } } },
        };
        let mut px: ^mut i32 = ^mut o.in.x;
        let mut py: ^mut i32 = ^mut o.list[1].ys[1];
        let ro: ^i32 = ^o.list[0].x;
        let tail: []mut i32 = o.in.ys[1..];
        pub const main = fn(): i32 {
            *px = 50;
            *py = 100;
            tail[0] = 70;
            return o.in.x + o.list[1].ys[1] + *ro + o.in.ys[1] - 100;
        };
    )") == 50 + 100 + 8 + 70 - 100);
    CHECK(helpers::raised(R"(
        let mut arr = [3]i32{ 1, 2, 3 };
        let mut p: ^mut i32 = ^mut arr[5];
        pub const main = fn(): i32 { return *p; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("Globals hold each other's addresses (#592)") {
    CHECK(helpers::compile_and_run(R"(
        const N = struct { v: i32, next: ^N };
        let mut n1: N = .{ .v = 1, .next = ^n2 };
        let n2: N = .{ .v = 2, .next = ^n1 };
        pub const main = fn(): i32 { return n1.next.v + n2.next.v * 10; };
    )") == 12);
    CHECK(helpers::compile_and_run(R"(
        const Node = struct { next: ^Node, v: i32 };
        const n1: Node = .{ .next = ^n2, .v = 1 };
        const n2: Node = .{ .next = ^n1, .v = 2 };
        pub const main = fn(): i32 { return n1.next.v * 10 + n1.next.next.v; };
    )") == 21);
    CHECK(helpers::compile_and_run(R"(
        const N = struct { v: i32, next: ^N };
        const n: N = .{ .v = 7, .next = ^n };
        let mut m: N = .{ .v = 9, .next = ^m };
        pub const main = fn(): i32 { return n.next.next.v + m.next.v; };
    )") == 16);
}

TEST_CASE("Globals reading each other's values are still a cycle (#592)") {
    CHECK(helpers::raised(R"(
        const a: i32 = b + 1;
        const b: i32 = a + 1;
        pub const main = fn(): i32 { return a; };
    )",
                          sema::error::CYCLIC_DEPENDENCY));
    CHECK(helpers::raised(R"(
        const N = struct { v: i32, next: ^mut N };
        const n1: N = .{ .v = 1, .next = ^mut n2 };
        const n2: N = .{ .v = 2, .next = ^mut n1 };
        pub const main = fn(): i32 { return n1.next.v; };
    )",
                          sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("A global's `.{}` can't fill a field default that reads a `let mut` global") {
    CHECK(helpers::raised(R"(
        const G = struct { x: i32 };
        let mut g: G = .{ .x = 5 };
        const S = struct { a: i32 = g.x };
        let mut inst: S = .{};
        pub const main = fn(): i32 { return inst.a; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        const G = struct { x: i32 };
        let mut g: G = .{ .x = 5 };
        const S = struct { a: i32 = g.x, pub const get = fn(&mut self): i32 { return 3; }; };
        let mut inst: S = .{};
        pub const main = fn(): i32 { return inst.get(); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));

    CHECK(helpers::compile_and_run(R"(
        const G = struct { x: i32 };
        let mut g: G = .{ .x = 5 };
        const S = struct { a: i32 = g.x };
        pub const main = fn(): i32 {
            g.x = 42;
            let inst: S = .{};
            return inst.a;
        };
    )") == 42);
}

TEST_CASE("a type constructor instance's `let` member has one address") {
    CHECK(helpers::compile_and_run(R"(
        const T = struct { pub a: i32, pub b: i32 };
        const G = fn(comptime E: type): type {
            return struct {
                pub let s: i32 = @sizeOf(E);
                pub let t: T = .{ .a = @sizeOf(E), .b = 2 };
                const own = fn(): ^i32 { return ^s; };
            };
        };
        const gs = fn(comptime E: type): ^i32 { return ^G(E).s; };
        const gt = fn(comptime E: type): ^T { return ^G(E).t; };
        pub const main = fn(): i32 {
            if (@intFromPtr(gs(u8)) != @intFromPtr(gs(u8))) { return 1; }
            if (@intFromPtr(gs(u8)) == @intFromPtr(gs(u16))) { return 2; }
            if (@intFromPtr(gt(u8)) != @intFromPtr(gt(u8))) { return 3; }
            if (@intFromPtr(G(u8).own()) != @intFromPtr(gs(u8))) { return 4; }
            return *gs(u16) + gt(u32).a + G(u8).s;
        };
    )") == 7);
}

TEST_CASE("a compile-time address of a static member names its global") {
    CHECK(helpers::compile_and_run(R"(
        const T = struct { pub a: i32, pub b: i32 };
        const S = struct { pub let t: T = .{ .a = 1, .b = 2 }; };
        const G = fn(comptime E: type): type {
            return struct { pub let t: T = .{ .a = @sizeOf(E), .b = 2 }; };
        };
        const P = struct { pub p: ^T };
        const K1 = P{ .p = ^S.t };
        const K2 = P{ .p = ^G(u8).t };
        let k3: P = .{ .p = ^G(u16).t };
        pub const main = fn(): i32 {
            if (K1.p != ^S.t) { return 1; }
            if (K2.p != ^G(u8).t) { return 2; }
            if (k3.p != ^G(u16).t) { return 3; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A sibling static member's compile-time address names its global (#1062)") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct {
            pub ctrl: ^mut u8,
            @[align(16)] pub let empty_ctrl: [16]u8 = @splat(0xff);
            pub const empty: Inner = .{ .ctrl = @constCast(@ptrCast(^u8, ^empty_ctrl)) };
        };
        const Box = fn(comptime T: type): type {
            return struct {
                pub p: ^T,
                pub let g: [4]T = @splat(7);
                pub const e: @This() = .{ .p = @ptrCast(^T, ^g) };
            };
        };
        pub const main = fn(): i32 {
            if (Inner.empty.ctrl != @constCast(@ptrCast(^u8, ^Inner.empty_ctrl))) { return 1; }
            if (Inner.empty.ctrl[0] != 0xff) { return 2; }
            if (Box(u32).e.p != @ptrCast(^u32, ^Box(u32).g)) { return 3; }
            if (Box(u32).e.p[3] != 7) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("a compile-time `^*r` of a reference to a global is the global's address") {
    CHECK(helpers::compile_and_run(R"(
        const T = struct { pub v: i32 };
        let t: T = .{ .v = 1 };
        const same = fn(r: &T, p: ^T): bool { return ^*r == p; };
        pub const main = fn(): i32 {
            const at_compile_time = same(&t, ^t);
            let at_run_time = same(&t, ^t);
            return (if (at_compile_time) 0 else 1) + (if (at_run_time) 0 else 2);
        };
    )") == 0);
}

TEST_CASE("threadlocal globals start from their initial values and keep writes") {
    // Darwin's dyld allocates each thread's variables with `malloc`, aligned to 16
    CHECK(helpers::compile_and_run(R"(
        threadlocal let mut counter: u64 = 41;
        threadlocal let mut words: [4]u32 = @splat(0);
        @[align(64)] threadlocal let mut aligned: u8 = 9;
        pub const main = fn(): i32 {
            counter += 1;
            words[3] = 5;
            const honored: usize = if comptime (@targetOs() == .macos) 16 else 64;
            if (@intFromPtr(^aligned) % honored != 0) return 1;
            return @intCast(i32, counter) + @intCast(i32, words[3] + words[0]) + aligned;
        };
    )") == 42 + 5 + 9);
}

TEST_CASE("A lone threadlocal narrower than a word starts from its initial value") {
    // Its segment is aligned to four bytes, which a block rounded to a word must not shift
    CHECK(helpers::compile_and_run(R"(
        threadlocal let mut small: u32 = 7;
        pub const main = fn(): i32 {
            small += 1;
            return @intCast(i32, small);
        };
    )") == 8);
    CHECK(helpers::compile_and_run(R"(
        threadlocal let mut flag: u8 = 3;
        threadlocal let mut byte: u8 = 0;
        pub const main = fn(): i32 {
            byte += 2;
            return flag + byte;
        };
    )") == 5);
}

} // namespace ghoti::tests
