#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/option.hh>

#include "compiler/ip/pool.hh"
#include "compiler/module/memory_loader.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

// The same GIR, or the same effects with values computed in another place
[[nodiscard]] auto builds(const helpers::build_check& outcome) -> bool { return outcome.built; }

} // namespace

TEST_CASE("`@TypeOf` of a `let mut` global asks only its type") {
    const auto outcome{built_source(R"(
        let mut a: i16 = undefined;
        let mut b: i64 = undefined;
        const same = @TypeOf(a, b) == i64;
        pub const main = fn(): i32 { return if comptime (same) 1 else 2; };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A runtime body writes and reads the fields and elements of comptime memory") {
    const auto outcome{built_source(R"(
        const P = struct { x: i32, y: i32 };
        pub const main = fn(): i32 {
            comptime let mut p: P = .{ .x = 1, .y = 2 };
            p.x = 10;
            p.y += 5;
            comptime let mut arr: [2]i32 = .{4, 5};
            arr[0] = 6;
            return p.x + p.y + arr[0] + arr[1];
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A compile-time reference or pointer writes the memory it names") {
    const auto outcome{built_source(R"(
        const S = struct { x: i32, arr: [3]mut i32 };
        const bump = fn(p: &mut i32): void { p += 5; };
        const first = fn(a: &mut [2]mut i32): &mut i32 { return &mut a[0]; };
        const t = fn(): i32 {
            let mut x: i32 = 4;
            let r = &mut x;
            r += 3;
            let p = ^mut x;
            *p = *p + 1;
            bump(&mut x);
            bump(&mut x);
            let mut s: S = .{ .x = 1, .arr = .{1, 2, 3} };
            let e = &mut s.arr[1];
            e = 20;
            let q = ^mut s;
            q.x = 7;
            let mut a = [_]mut i32{1, 2};
            let f = first(&mut a);
            f = 30;
            return x + r + s.x + s.arr[1] + a[0];
        };
        const folded = t();
        pub const main = fn(): i32 { return folded; };
    )")};
    CHECK(builds(outcome));

    const auto run{helpers::analyze_accepted(R"(
        const bump = fn(p: &mut i32): void { p += 5; };
        const t = fn(): i32 {
            let mut x: i32 = 4;
            bump(&mut x);
            bump(&mut x);
            return x;
        };
        const folded = t();
        pub const main = fn(): i32 { return folded; };
    )")};
    CHECK(run.gir().contains("ret i32 14"));
}

TEST_CASE("A match capture of a compile-time aggregate is read at runtime") {
    const auto outcome{built_source(R"(
        const Color = enum { red, green, blue };
        pub const main = fn(): i32 {
            return match comptime (@typeInfo(Color)) {
                .@"enum"(|e|) => if (e.exhaustive) 1 else 0,
                _ => -1,
            };
        };
    )")};
    CHECK(builds(outcome));
}

// #446: a `^fn` field of a constant struct holds the function like an erased `fn` field
TEST_CASE("A function in a constant struct's `^fn` field is called through it") {
    constexpr std::string_view source{R"(
        const dbl = fn(x: i32): i32 { return x * 2; };
        const Hook = struct { f: ^fn(x: i32): i32 };
        const HOOK = Hook{ .f = dbl };
        pub const main = fn(): i32 { return HOOK.f(5); };
    )"};
    const auto                 outcome{built_source(source)};
    CHECK(builds(outcome));

    const auto  run{helpers::analyze_accepted(source)};
    const auto& globals{run.out().gir->get_globals()};
    const auto  global{
        std::ranges::find_if(globals, [](const auto g) { return g->name == "HOOK"; })};
    REQUIRE(global != globals.end());
    REQUIRE((*global)->const_init);
    const auto& init{run.pool().value_at(*(*global)->const_init).data};
    REQUIRE(init.is<ip::aggregate_value>());
    const auto field{init.as<ip::aggregate_value>().elements.front()};
    REQUIRE(field);
    const auto& f{run.pool().value_at(*field).data};
    REQUIRE(f.is<std::string>());
    CHECK(f.as<std::string>() == "dbl");
}

TEST_CASE("A method on comptime memory runs at compile time and writes it") {
    const auto outcome{built_source(R"(
        const Counter = struct {
            n: i32,
            pub const bump = fn(&mut self, by: i32): i32 {
                self.n += by;
                return self.n;
            };
        };
        pub const main = fn(): i32 {
            comptime let mut c: Counter = .{ .n = 1 };
            comptime let mut last: i32 = 0;
            last = c.bump(4);
            last = c.bump(last);
            return last + c.n;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("An `if comptime` reads a compile-time-only value's elements") {
    const auto outcome{built_source(R"(
        const U = union(enum) { some: i32, none: void };
        const eql = fn(a: []u8, b: []u8): bool {
            if (a.len != b.len) return false;
            for (a, b) |x, y| { if (x != y) return false; }
            return true;
        };
        const shape = fn(comptime T: type): i32 {
            const fields = @typeInfo(T).union.fields;
            if comptime (eql(fields[0].name, "some")) { return 1; }
            return 0;
        };
        pub const main = fn(): i32 { return shape(U); };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A parameterized impl names its target's ctor through an alias") {
    const auto run{helpers::analyze_accepted(R"(
        const Named = interface { const name = fn(&self): i32; };
        const Box = fn(comptime T: type): type { return struct { v: T }; };
        const Alias = Box;
        impl(T: type) Named for Alias(T) {
            const name = fn(&self): i32 { return 7; };
        }
        pub const main = fn(): i32 {
            return if comptime (@implements(Box(i32), Named)) 1 else 2;
        };
    )")};
    CHECK(run.gir().contains("ret i32 1"));
}

TEST_CASE("A compile-time slice or element pointer writes the array it views") {
    const auto outcome{built_source(R"(
        const fill = fn(s: []mut i32): void { s[0] = 40; };
        const get = fn(s: []mut? i32, i: usize): &mut? i32 { return &mut? s[i]; };
        const t = fn(): i32 {
            let a = [_]mut i32{1, 2, 3};
            fill(a[..]);
            let s: []mut i32 = a[1..];
            s[0] = 50;
            let inner: []mut i32 = s[1..];
            inner[0] = 60;
            let e = get(a[..], 2);
            e += 1;
            let mut b = [3]mut i32{ 1, 2, 3 };
            let p: ^mut i32 = b.ptr;
            p[2] = 4;
            let q = ^mut b[1];
            q[1] += 1;
            return a[0] + a[1] + a[2] + @intCast(i32, s.len) + b[2] + p[1] * 10;
        };
        const folded = t();
        pub const main = fn(): i32 { return folded + t(); };
    )")};
    CHECK(builds(outcome));

    const auto run{helpers::analyze_accepted(R"(
        const fill = fn(s: []mut i32): void { s[0] = 40; };
        const t = fn(): i32 { let a = [_]mut i32{1, 2, 3}; fill(a[..]); return a[0]; };
        const folded = t();
        pub const main = fn(): i32 { return folded; };
    )")};
    CHECK(run.gir().contains("ret i32 40"));
}

TEST_CASE("Comptime memory holds union fields and vector lanes") {
    const auto outcome{built_source(R"(
        const U = union(enum) { i: i32, f: f64 };
        const W = struct { u: U, xs: [3]i32 };
        const build = fn(): i32 {
            comptime let mut w: W = .{ .u = .{ .i = 1 }, .xs = .{ 1, 2, 3 } };
            w.u.i += 4;
            w.u.f = 2.5;
            return w.xs[2] + @as(i32, @intFromFloat(w.u.f * 2.0));
        };
        const iota = fn(comptime V: type): V {
            let mut v: V = undefined;
            for (0..@typeInfo(V).vector.len) |i| { v[i] = @intCast(i); }
            return v;
        };
        const AT = build();
        pub const main = fn(): i32 {
            comptime {
                const v = iota(@Vector(4, u8));
                @assert(v[3] == 3);
            }
            return AT;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A compile-time dereference reads a known slice or undefined pointer") {
    const auto outcome{built_source(R"(
        const p: ^i32 = undefined;
        const val_p = *p;
        const pick = fn(): [2]u8 {
            const s = "hello";
            return *s[1..3];
        };
        const x = pick();
        pub const main = fn(): i32 {
            let r: i32 = x[0] + x[1];
            return r - 200;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("Range copies and memory builtins write compile-time memory") {
    const auto run{helpers::analyze_accepted(R"(
        const build = fn(): [4]u8 {
            let mut buf: [4]mut u8 = .{ 0, 0, 0, 0 };
            buf[1..3] = [2]u8{ 5, 6 };
            buf[2..][1] = 9;
            return buf;
        };
        const filled = fn(): [3]u8 {
            let mut buf: [3]mut u8 = undefined;
            @memset(buf[0..], 7);
            let src: [2]u8 = .{ 1, 2 };
            @memcpy(buf[1..], src[0..]);
            return buf;
        };
        const x = build();
        const y = filled();
        const digits = @as(i32, x[0]) * 1000 + @as(i32, x[1]) * 100 + @as(i32, x[2]) * 10 +
                       @as(i32, x[3]);
        const filled_digits = @as(i32, y[0]) * 100 + @as(i32, y[1]) * 10 + @as(i32, y[2]);
    )")};
    CHECK(run.int_value("digits") == 569);
    CHECK(run.int_value("filled_digits") == 712);
}

TEST_CASE("A `@bitCast` of an array a range copy filled reads every copied byte") {
    const auto run{helpers::analyze_accepted(R"(
        const via_cast = fn(bytes: []u8): u64 {
            let mut buf: [8]mut u8 = undefined;
            @memcpy(buf[0..], bytes[0..8]);
            return @bitCast(u64, buf);
        };
        const folded = via_cast("ABCDEFGH");
    )")};
    CHECK(run.int_text("folded") == "5208208757389214273"); // 0x4847464544434241
}

TEST_CASE("A range copy takes an untyped `.{...}` source and a dereferenced range") {
    const auto outcome{built_source(R"(
        pub const main = fn(): i32 {
            let mut a: [4]mut u8 = .{ 1, 2, 3, 4 };
            a[2..] = .{ 7, 8 };
            let b: [2]u8 = .{ 9, 6 };
            *a[0..2] = b;
            return @as(i32, a[0]) + @as(i32, a[3]);
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("A global reads a module-level `comptime let mut` as what it holds") {
    const auto run{helpers::analyze_accepted(R"(
        comptime let mut counter: i32 = 3;
        const seen = counter;
    )")};
    CHECK(run.int_value("seen") == 3);
}

TEST_CASE("A compile-time pointer or reference reaches a stored array and a stored slice") {
    const auto run{helpers::analyze_accepted(R"(
        const through_mut = fn(): i32 {
            let mut a: [3]mut i32 = .{ 1, 2, 3 };
            let p = ^mut a;
            return p[1];
        };
        const through_const = fn(): i32 {
            const a: [3]i32 = .{ 4, 5, 6 };
            const p = ^a;
            return p[2];
        };
        const slice_len = fn(): usize {
            let mut a: [3]mut i32 = .{ 1, 2, 3 };
            let s: []mut i32 = a[1..];
            let r = &s;
            return r.len;
        };
        const mut_elem = through_mut();
        const const_elem = through_const();
        const len: i32 = @intCast(slice_len());
    )")};
    CHECK(run.int_value("mut_elem") == 2);
    CHECK(run.int_value("const_elem") == 6);
    CHECK(run.int_value("len") == 2);
}

TEST_CASE("A compile-time `@memset` fills wide elements with the value, not its byte (#1071)") {
    const auto run{helpers::analyze_accepted(R"(
        const fill = fn(): u16 {
            let mut a: [2]mut u16 = undefined;
            @memset(a[0..], 1);
            return a[1];
        };
        const signed = fn(): i32 {
            let mut a: [2]mut i32 = undefined;
            @memset(a[0..], 255);
            return a[0];
        };
        const wide: i32 = fill();
        const all_ones = signed();
    )")};
    CHECK(run.int_value("wide") == 1);
    CHECK(run.int_value("all_ones") == 255);
}

TEST_CASE("A compile-time `for` over only an open range is rejected as at runtime") {
    CHECK(helpers::raised(R"(
        const count = fn(): i32 {
            let mut n: i32 = 0;
            for (0..) |i| {
                if (i == 4) { break; }
                n += 1;
            }
            return n;
        };
        const counted = count();
    )",
                          sema::error::ILLEGAL_OPEN_RANGE));
}

TEST_CASE("A compile-time element pointer slices the elements from where it points") {
    const auto run{helpers::analyze_accepted(R"(
        const t = fn(): i32 {
            let mut a: [4]mut i32 = .{ 1, 2, 3, 4 };
            let p: ^mut i32 = ^mut a[1];
            let s = p[0..2];
            s[1] = 30;
            return a[2] + @as(i32, @intCast(s.len));
        };
        const sliced = t();
    )")};
    CHECK(run.int_value("sliced") == 32);
}

TEST_CASE("`@field(x, name) = v` stores into the field a compile-time name picks") {
    const auto run{helpers::analyze_accepted(R"(
        const S = struct { x: i32, y: i32 };
        const n = "y";
        const t = fn(): i32 {
            let mut s: S = .{ .x = 1, .y = 2 };
            @field(s, n) = 7;
            return s.y;
        };
        const stored = t();
    )")};
    CHECK(run.int_value("stored") == 7);

    const auto outcome{built_source(R"(
        const S = struct { x: i32, y: i32 };
        const n = "x";
        pub const main = fn(): i32 {
            let mut s: S = .{ .x = 1, .y = 2 };
            @field(s, n) = 5;
            return s.x;
        };
    )")};
    CHECK(builds(outcome));
}

TEST_CASE("Compile-time memory mistakes are errors") {
    CHECK(helpers::raised("const f = fn(): void { @[align(8)] let mut x = undefined; x = 1; };",
                          sema::error::ILLEGAL_ATTRIBUTE));
    CHECK(helpers::raised("const f = fn(): i32 { @[align(8)] const x: i32 = 1; return x; };",
                          sema::error::ILLEGAL_ATTRIBUTE));
    CHECK(helpers::raised("const f = fn(): i32 { const x: i32 = blk: { if (true) return 1; break "
                          ":blk 2; }; return x; };",
                          sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised(R"(
        const t = fn(): i32 { let mut x = undefined; let p = &mut x; x = 3; return 0; };
        const folded = t();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const f = fn(): void { const p = &.{ 1, 2 }; };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const g = fn(): i32 { return 1; };
        const f = fn(): void { let mut h: fn(): i32 = g; let p = ^mut h; *p = g; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(R"(
        const t = fn(): i32 { let mut x: i32 = 0; @memset(x, 0); return x; };
        const folded = t();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const t = fn(): u8 { let mut a: [2]mut u8 = undefined; let v: i32 = 5; @memcpy(a[0..], v); return a[0]; };
        const folded = t();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const t = fn(): usize { const p: ^i32 = undefined; const s = p[0..2]; return s.len; };
        const folded = t();
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A compile-time `[]mut` coercion of a stored array writes the array") {
    const auto run{helpers::analyze_accepted(R"(
        const t = fn(): i32 {
            let mut a: [2]mut i32 = .{ 1, 2 };
            let s: []mut i32 = a[..];
            s[1] = 7;
            return a[1];
        };
        const written = t();
    )")};
    CHECK(run.int_value("written") == 7);
}

TEST_CASE("A compile-time address can't outlive the local it names") {
    // A slice of a callee's local
    CHECK(helpers::raised(R"(
        const t = fn(): []i32 {
            let mut buf: [4]mut i32 = .{ 1, 2, 3, 4 };
            return buf[0..2];
        };
        const v = t();
        pub const main = fn(): i32 { return v[1]; };
    )",
                          sema::error::ESCAPING_LOCAL_REFERENCE));

    // One held in a struct, whose other fields are fine
    CHECK(helpers::raised(R"(
        const S = struct { p: ^mut i32, n: i32 };
        const t = fn(): S { let mut x: i32 = 5; x += 1; return .{ .p = ^mut x, .n = 3 }; };
        const v = t();
        pub const main = fn(): i32 { return v.n; };
    )",
                          sema::error::ESCAPING_LOCAL_REFERENCE));

    // One a module-level block yields, with no call around it
    CHECK(helpers::raised(R"(
        const v = blk: {
            let mut buf: [4]mut i32 = .{ 1, 2, 3, 4 };
            break :blk buf[0..2];
        };
        pub const main = fn(): i32 { return v[1]; };
    )",
                          sema::error::ESCAPING_LOCAL_REFERENCE));
}

TEST_CASE("A compile-time call returns addresses its caller gave it, and copies of its locals") {
    const auto run{helpers::analyze_accepted(R"(
        const tail = fn(s: []mut i32): []mut i32 { return s[1..]; };
        const through = fn(): i32 {
            let mut buf: [3]mut i32 = .{ 1, 2, 3 };
            tail(buf[..])[0] = 20;
            return buf[1];
        };
        const copied = fn(): [2]i32 {
            let mut buf: [2]mut i32 = undefined;
            buf[0] = 4;
            buf[1] = 5;
            return buf;
        };
        const fixed = fn(): []i32 {
            let buf: [4]i32 = .{ 1, 2, 3, 4 };
            return buf[0..2];
        };
        const written = through();
        const array = copied();
        const element: i32 = array[1];
        const slice = fixed();
        const sliced: i32 = slice[1];
    )")};
    CHECK(run.int_value("written") == 20);
    CHECK(run.int_value("element") == 5);
    CHECK(run.int_value("sliced") == 2);
}

TEST_CASE("A module-level address of a `comptime let mut` stays at compile time") {
    const auto outcome{built_source(R"(
        comptime let mut n: i32 = 4;
        const p = &mut n;
        comptime { p = 6; }
        const v: i32 = n;
        pub const main = fn(): i32 { return v; };
    )")};
    CHECK(builds(outcome));

    CHECK(helpers::raised(R"(
        comptime let mut n: i32 = 4;
        let p = ^mut n;
    )",
                          sema::error::COMPTIME_MUT_ADDRESS_OF));
    CHECK(helpers::raised(R"(
        comptime let mut n: i32 = 4;
        const p = ^mut n;
        const get = fn(q: ^mut i32): i32 { return *q; };
        pub const main = fn(): i32 { return get(p); };
    )",
                          sema::error::COMPTIME_MUT_ADDRESS_OF));
}

TEST_CASE("A compile-time call given a `dyn` reads what its object holds now") {
    const auto run{helpers::analyze_accepted(R"(
        const V = interface { pub const get = fn(&self): i32; };
        const A = struct { n: i32 };
        impl V for A { pub const get = fn(&self): i32 { return self.n; }; }
        const read = fn(h: &dyn V): i32 { return h.get(); };
        const t = fn(): i32 {
            let mut a: A = .{ .n = 1 };
            let first = read(&a);
            a.n = 10;
            return first + read(&a);
        };
        const total = t();
    )")};
    CHECK(run.int_value("total") == 11);
}

} // namespace ghoti::tests
