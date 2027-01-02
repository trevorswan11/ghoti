#include <algorithm>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "types/ip/pool.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

// The same GIR, or the same effects with values computed in another place
[[nodiscard]] auto builds(const helpers::build_check& outcome) -> bool { return outcome.built; }

// Reaches the compile-time heap from functions that are also analyzed as runtime code
constexpr std::string_view HEAP{R"(
const heap = fn(len: usize, alignment: usize): ^mut u8 {
    if comptime { return @comptimeAlloc(len, alignment); }
    unreachable;
};
const release = fn(p: ^mut u8): void {
    if comptime { @comptimeFree(p); return; }
    unreachable;
};
)"};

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
        const S = struct { x: i32, arr: [3]i32 };
        const bump = fn(p: &mut i32): void { p += 5; };
        const first = fn(a: &mut [2]i32): &mut i32 { return &mut a[0]; };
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
            let mut a = [_]i32{1, 2};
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
            let mut a = [_]i32{1, 2, 3};
            fill(a[..]);
            let s: []mut i32 = a[1..];
            s[0] = 50;
            let inner: []mut i32 = s[1..];
            inner[0] = 60;
            let e = get(a[..], 2);
            e += 1;
            let mut b = [3]i32{ 1, 2, 3 };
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
        const t = fn(): i32 { let mut a = [_]i32{1, 2, 3}; fill(a[..]); return a[0]; };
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
            let mut v: V = @splat(undefined);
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
            let mut buf: [4]u8 = .{ 0, 0, 0, 0 };
            buf[1..3] = [2]u8{ 5, 6 };
            buf[2..][1] = 9;
            return buf;
        };
        const filled = fn(): [3]u8 {
            let mut buf: [3]u8 = undefined;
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
            let mut buf: [8]u8 = undefined;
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
            let mut a: [4]u8 = .{ 1, 2, 3, 4 };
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
            let mut a: [3]i32 = .{ 1, 2, 3 };
            let p = ^mut a;
            return (*p)[1];
        };
        const through_const = fn(): i32 {
            const a: [3]i32 = .{ 4, 5, 6 };
            const p = ^a;
            return (*p)[2];
        };
        const slice_len = fn(): usize {
            let mut a: [3]i32 = .{ 1, 2, 3 };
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
            let mut a: [2]u16 = undefined;
            @memset(a[0..], 1);
            return a[1];
        };
        const signed = fn(): i32 {
            let mut a: [2]i32 = undefined;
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
            let mut a: [4]i32 = .{ 1, 2, 3, 4 };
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
        const f = fn(): void { let p: ^fn(): i32 = g; *p = g; };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(R"(
        const t = fn(): i32 { let mut x: i32 = 0; @memset(x, 0); return x; };
        const folded = t();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const t = fn(): u8 { let mut a: [2]u8 = undefined; let v: i32 = 5; @memcpy(a[0..], v); return a[0]; };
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
            let mut a: [2]i32 = .{ 1, 2 };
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
            let mut buf: [4]i32 = .{ 1, 2, 3, 4 };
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
            let mut buf: [4]i32 = .{ 1, 2, 3, 4 };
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
            let mut buf: [3]i32 = .{ 1, 2, 3 };
            tail(buf[..])[0] = 20;
            return buf[1];
        };
        const copied = fn(): [2]i32 {
            let mut buf: [2]i32 = @splat(undefined);
            buf[0] = 4;
            buf[1] = 5;
            return buf;
        };
        const fixed = fn(): []i32 {
            if comptime {
                let buf: [4]i32 = .{ 1, 2, 3, 4 };
                return buf[0..2];
            } else {
                return &.{};
            }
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

TEST_CASE("A compile-time address is an error once its memory has ended") {
    // Stored through a parameter, so it outlives the call that made it
    CHECK(helpers::raised(R"(
        const S = struct { p: ^mut i32 };
        const keep = fn(s: &mut S): void { let mut x: i32 = 5; x += 1; s.p = ^mut x; };
        const t = fn(): i32 {
            let mut z: i32 = 1;
            let mut s: S = .{ .p = ^mut z };
            keep(&mut s);
            let mut y: i32 = 9;
            *s.p = 77;
            y += 1;
            return y;
        };
        const v = t();
    )",
                          sema::error::ESCAPING_LOCAL_REFERENCE));
}

TEST_CASE("A cast compile-time pointer is used only as the type its memory has") {
    const auto run{helpers::analyze_accepted(R"(
        const back = fn(): i32 {
            let mut a: [3]i32 = .{ 1, 2, 3 };
            let raw = @ptrCast(^mut u8, ^mut a[1]);
            let p = @ptrCast(^mut i32, raw);
            p[1] = 30;
            return p[0] + a[2];
        };
        const first = fn(): i32 {
            let mut a: [3]i32 = .{ 1, 2, 3 };
            let p = @ptrCast(^mut i32, ^mut a);
            p[2] = 9;
            let whole = @ptrCast(^mut [3]i32, p);
            return (*whole)[2];
        };
        const bytes = fn(): i32 {
            let mut a: [3]i32 = .{ 1, 2, 3 };
            let raw = @sliceFromPtr(@ptrCast(^mut u8, ^mut a[0]), 12uz);
            let p = @ptrCast(^mut i32, raw.ptr);
            return p[1] + @as(i32, @intCast(raw.len));
        };
        const there_and_back = back();
        const as_first = first();
        const from_bytes = bytes();
    )")};
    CHECK(run.int_value("there_and_back") == 32);
    CHECK(run.int_value("as_first") == 9);
    CHECK(run.int_value("from_bytes") == 14);

    CHECK(helpers::raised(R"(
        const t = fn(): i32 {
            let mut buf: [16]u8 = undefined;
            let p = @ptrCast(^mut i32, ^mut buf[0]);
            *p = 7;
            return *p;
        };
        const v = t();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const t = fn(): u8 {
            let mut a: [2]i32 = .{ 1, 2 };
            let raw = @sliceFromPtr(@ptrCast(^mut u8, ^mut a[0]), 8uz);
            return raw[0];
        };
        const v = t();
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("`@sliceFromPtr` makes a slice at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const written = fn(): i32 {
            let mut a: [4]i32 = .{ 1, 2, 3, 4 };
            let s = @sliceFromPtr(a[1..2].ptr, 3uz);
            s[2] = 40;
            return a[3] + @as(i32, @intCast(s.len));
        };
        const none = fn(): usize {
            return @sliceFromPtr(@ptrFromInt(^mut i32, 16uz), 0uz).len;
        };
        const constant = fn(): i32 {
            let a: [3]i32 = .{ 5, 6, 7 };
            let s = @sliceFromPtr(a[..].ptr, 2uz);
            return s[1] + @as(i32, @intCast(s.len));
        };
        const through = written();
        const empty: i32 = @intCast(none());
        const copied = constant();
    )")};
    CHECK(run.int_value("through") == 43);
    CHECK(run.int_value("empty") == 0);
    CHECK(run.int_value("copied") == 8);

    const auto past_end{GENERATE(as<std::string_view>{},
                                 "let s = @sliceFromPtr(^mut a[1], 4uz);",
                                 "let mut x: i32 = 1; let s = @sliceFromPtr(^mut x, 2uz);",
                                 "let s = @sliceFromPtr(@ptrFromInt(^mut i32, 16uz), 1uz);")};
    CAPTURE(past_end);
    CHECK(helpers::raised(fmt::format(R"(
        const t = fn(): usize {{
            let mut a: [4]i32 = .{{ 1, 2, 3, 4 }};
            a[0] = 2;
            {}
            return s.len;
        }};
        const v = t();
    )",
                                      past_end),
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A compile-time slice's length is assigned") {
    const auto run{helpers::analyze_accepted(R"(
        const List = struct<'r> {
            items: []'r mut i32,
            pub const push = fn(&mut self, item: i32): void {
                self.items.len += 1;
                self.items[self.items.len - 1] = item;
            };
        };
        const local = fn(): i32 {
            let mut a: [4]i32 = .{ 1, 2, 3, 4 };
            let mut s: []mut i32 = a[..];
            s.len = 2;
            s.len += 1;
            s[2] = 30;
            return a[2] + @as(i32, @intCast(s.len));
        };
        const field = fn(): i32 {
            let mut a: [4]i32 = undefined;
            let mut list: List = .{ .items = a[..0] };
            list.push(5);
            list.push(6);
            return a[0] * 10 + a[1] + @as(i32, @intCast(list.items.len)) * 100;
        };
        const known = fn(): i32 {
            let mut s: []i32 = &.{ 1, 2, 3 };
            s.len = 2;
            return s[1] + @as(i32, @intCast(s.len));
        };
        const in_local = local();
        const in_field = field();
        const of_constant = known();
    )")};
    CHECK(run.int_value("in_local") == 33);
    CHECK(run.int_value("in_field") == 256);
    CHECK(run.int_value("of_constant") == 4);

    CHECK(helpers::raised(R"(
        const t = fn(): usize {
            let mut a: [4]i32 = .{ 1, 2, 3, 4 };
            let mut s: []mut i32 = a[1..];
            s.len = 4;
            return s.len;
        };
        const v = t();
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("`@returnAddress()` is zero at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const t = fn(): usize { return @returnAddress(); };
        const address: i32 = @intCast(t());
    )")};
    CHECK(run.int_value("address") == 0);
}

TEST_CASE("A compile-time `dyn` made from a pointer is called") {
    const auto run{helpers::analyze_accepted(R"(
        const V = interface { pub const add = fn(&mut self, n: i32): i32; };
        const A = struct { n: i32 };
        impl V for A { pub const add = fn(&mut self, n: i32): i32 { self.n += n; return self.n; }; }
        const H = struct { vtable: ^mut dyn V };
        comptime let mut lasting: A = .{ .n = 1 };
        const held: H = .{ .vtable = ^mut lasting };
        const use = fn(h: H): i32 { return h.vtable.add(5); };
        const t = fn(): i32 {
            let mut a: A = .{ .n = 100 };
            let h: H = .{ .vtable = ^mut a };
            return use(h) + a.n;
        };
        const in_local = t();
        comptime let mut total: i32 = 0;
        comptime { total = use(held) + use(held); }
        const in_lasting = total;
    )")};
    CHECK(run.int_value("in_local") == 210);
    CHECK(run.int_value("in_lasting") == 17);
}

TEST_CASE("A `@comptimeAlloc` block takes its type from its first cast") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const ints = fn(): i32 {
            let p = @ptrCast(^mut i32, heap(12, 4));
            let s = @sliceFromPtr(p, 3uz);
            s[0] = 1;
            s[1] = 2;
            s[2] = s[0] + s[1];
            let total = s[0] + s[1] + s[2];
            release(@ptrCast(^mut u8, p));
            return total;
        };
        const bytes = fn(): u8 {
            let p = @ptrCast(^mut u8, heap(4, 1));
            p[3] = 9;
            let v = p[3];
            release(p);
            return v;
        };
        const S = struct { a: i32, b: i64 };
        const one = fn(): i64 {
            let p = @ptrCast(^mut S, heap(@sizeOf(S), @alignOf(S)));
            p.a = 3;
            p.b = 40;
            return @as(i64, p.a) + p.b;
        };
        const summed = ints();
        const byte: i32 = bytes();
        const in_struct: i32 = @intCast(one());
    )")};
    CHECK(run.int_value("summed") == 6);
    CHECK(run.int_value("byte") == 9);
    CHECK(run.int_value("in_struct") == 43);
}

TEST_CASE("A `@comptimeAlloc` block is typed once, by a cast that fits it") {
    const auto first{[](std::string_view body) -> stdx::option<sema::error> {
        const auto found{helpers::analysis_run{std::string{HEAP} + fmt::format(R"(
            const t = fn(): i32 {{
                {}
                return 0;
            }};
            const v = t();
        )",
                                                                               body)}
                             .codes()};
        return found.empty() ? stdx::none : stdx::option<sema::error>{found.front()};
    }};

    CHECK(first("let p = @ptrCast(^mut i32, heap(6, 4));") == sema::error::COMPTIME_BLOCK_SIZE);
    CHECK(first("let p = @ptrCast(^mut i64, heap(8, 4));") ==
          sema::error::COMPTIME_BLOCK_ALIGNMENT);
    CHECK(first("let p = heap(4, 1); p[0] = 1;") == sema::error::COMPTIME_BLOCK_UNTYPED);
    CHECK(first("let p = heap(0, 1);") == sema::error::COMPTIME_ALLOC_EMPTY);
    CHECK(first("let p = heap(4, 3);") == sema::error::COMPTIME_ALLOC_ALIGNMENT);

    // A later cast to another type is a recast, which only a cast back may use
    CHECK(first(R"(
        let p = @ptrCast(^mut i32, heap(8, 4));
        let q = @ptrCast(^mut u16, p);
        q[0] = 1;
    )") == sema::error::TYPE_MISMATCH);
}

TEST_CASE("`@comptimeFree` checks what it frees, and freed memory isn't used again") {
    const auto run{[](std::string_view body) {
        return helpers::analysis_run{std::string{HEAP} + fmt::format(R"(
            const t = fn(): i32 {{
                let p = @ptrCast(^mut i32, heap(8, 4));
                p[0] = 1;
                {}
                return 0;
            }};
            const v = t();
        )",
                                                                     body)};
    }};
    // The note points at where the block was freed
    const auto has_freed_note{
        [](const helpers::analysis_run& r) { return !r.out().diagnostics[0].get_notes().empty(); }};

    const auto after{run("release(@ptrCast(^mut u8, p)); return p[0];")};
    REQUIRE(!after.codes().empty());
    CHECK(after.codes().front() == sema::error::COMPTIME_USE_AFTER_FREE);
    CHECK(has_freed_note(after));

    const auto looped{
        run("for (@sliceFromPtr(p, 2)) |x| { _ = x; release(@ptrCast(^mut u8, p)); }")};
    REQUIRE(!looped.codes().empty());
    CHECK(looped.codes().front() == sema::error::COMPTIME_USE_AFTER_FREE);
    CHECK(has_freed_note(looped));

    const auto twice{run("release(@ptrCast(^mut u8, p)); release(@ptrCast(^mut u8, p));")};
    REQUIRE(!twice.codes().empty());
    CHECK(twice.codes().front() == sema::error::COMPTIME_DOUBLE_FREE);
    CHECK(has_freed_note(twice));

    const auto inside{run("release(@ptrCast(^mut u8, ^mut p[1]));")};
    REQUIRE(!inside.codes().empty());
    CHECK(inside.codes().front() == sema::error::COMPTIME_INVALID_FREE);

    const auto local{run("let mut x: i32 = 1; release(@ptrCast(^mut u8, ^mut x));")};
    REQUIRE(!local.codes().empty());
    CHECK(local.codes().front() == sema::error::COMPTIME_INVALID_FREE);
}

TEST_CASE("The compile-time heap is only for compile-time code") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let p = @comptimeAlloc(4, 4);
            return 0;
        };
    )",
                          sema::error::COMPILE_TIME_ONLY_VALUE));
}

TEST_CASE("Heap memory outlives the call that made it, and each call makes its own") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const make = fn(n: i32): ^mut i32 {
            let p = @ptrCast(^mut i32, heap(4, 4));
            *p = n;
            return p;
        };
        const t = fn(): i32 {
            let a = make(5);
            let b = make(5);
            *a = 7;
            return *a + *b;
        };
        const kept = t();
    )")};
    CHECK(run.int_value("kept") == 12);
}

TEST_CASE("A store through a reference can't happen under a runtime branch") {
    CHECK(helpers::raised(R"(
        const bump = fn(p: &mut i32): void { p += 1; };
        pub const main = fn(): i32 {
            comptime let mut x: i32 = 0;
            let mut n: i32 = 1;
            n += 1;
            if (n > 1) {
                comptime { bump(&mut x); }
            }
            return x;
        };
    )",
                          sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE));
}

TEST_CASE("Heap memory a `const` holds becomes read-only") {
    const auto first{[](std::string_view program) -> stdx::option<sema::error> {
        const auto found{helpers::analysis_run{std::string{HEAP} + std::string{program}}.codes()};
        return found.empty() ? stdx::none : stdx::option<sema::error>{found.front()};
    }};

    // A mutable pointer can't point into a read-only global, even inside what is kept
    CHECK(first(R"(
        const make = fn(): []mut u32 { return @sliceFromPtr(@ptrCast(^mut u32, heap(4, 4)), 1uz); };
        const kept: []mut u32 = make();
    )") == sema::error::ASSIGNMENT_TO_CONST);
    CHECK(first(R"(
        const List = struct { items: []mut u32 };
        const make = fn(): List {
            return .{ .items = @sliceFromPtr(@ptrCast(^mut u32, heap(4, 4)), 1uz) };
        };
        const kept: List = make();
    )") == sema::error::ASSIGNMENT_TO_CONST);

    // A block given as a comptime argument is frozen, so the caller can't change it after
    const auto after{helpers::analysis_run{std::string{HEAP} + R"(
        const first_of = fn(comptime s: []u32): u32 { return s[0]; };
        const t = fn(): u32 {
            let s = @sliceFromPtr(@ptrCast(^mut u32, heap(8, 4)), 2uz);
            s[0] = 1;
            s[1] = 2;
            let got = first_of(s);
            s[0] = 5;
            return got;
        };
        const v = t();
    )"}
                         .codes()};
    CHECK(std::ranges::contains(after, sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A compile-time block given as a comptime argument names its instance by contents") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const sum = fn(comptime s: []u32): u32 { return s[0] + s[1]; };
        const make = fn(a: u32, b: u32): []u32 {
            let s = @sliceFromPtr(@ptrCast(^mut u32, heap(8, 4)), 2uz);
            s[0] = a;
            s[1] = b;
            return s;
        };
        const t = fn(): u32 { return sum(make(1, 2)) * 10 + sum(make(3, 4)); };
        const v: i32 = @intCast(t());
    )")};
    CHECK(run.int_value("v") == 37);
}

TEST_CASE("An escaping compile-time local is an escaping reference") {
    const auto found{helpers::analysis_run{R"(
        const t = fn(): []i32 {
            let mut buf: [2]i32 = .{ 1, 2 };
            return buf[0..2];
        };
        const v = t();
    )"}
                         .codes()};
    REQUIRE(!found.empty());
    CHECK(found.front() == sema::error::ESCAPING_LOCAL_REFERENCE);
}

TEST_CASE("Indexing a slice of a `let mut` global at compile time needs runtime") {
    CHECK(helpers::raised(R"(
        let mut g: [3]u32 = .{ 1, 2, 3 };
        const s: []u32 = g[0..2];
        const x = s[1];
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A compile-time slice is cast to its sentinel form and coerces back") {
    const auto run{helpers::analyze_accepted(R"(
        const t = fn(): usize {
            let mut buf: [4]u8 = .{ 1, 2, 3, 0 };
            let mut plain: []mut u8 = buf[0..3];
            let z: [:0]mut u8 = *@ptrCast(^mut [:0]mut u8, ^mut plain);
            let back: []u8 = z;
            return back.len * 10 + @as(usize, z[2]);
        };
        const v: i32 = @intCast(t());
    )")};
    CHECK(run.int_value("v") == 33);
}

TEST_CASE("A heap block used as bytes holds values of any type at any offset") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const V = @Vector(16, u8);
        const masked = fn(): u32 {
            let raw = @sliceFromPtr(heap(64, 16), 64uz);
            let ctrl = raw.ptr + 32;
            @memset(@sliceFromPtr(ctrl, 32uz), 0xff);
            *(ctrl + 2) = 7;
            let v: V = @maskedLoad(@ptrCast(^u8, ctrl), @splat(@Vector(16, bool), true), undefined);
            return @as(u32, v[2]) * 1000 + v[0];
        };
        const vectors = fn(): u32 {
            let raw = @sliceFromPtr(heap(64, 16), 64uz);
            let ctrl = raw.ptr + 32;
            @memset(@sliceFromPtr(ctrl, 32uz), 0xff);
            *@ptrCast(^align(16) mut V, @alignCast(^align(16) mut u8, ctrl)) = @splat(3);
            *(ctrl + 4) = 9;
            return @as(u32, *(ctrl + 3)) * 10000 + @as(u32, *(ctrl + 4)) * 1000 + *(ctrl + 20);
        };
        const T = struct { u32, u64 };
        const buckets = fn(): u64 {
            let raw = @sliceFromPtr(heap(64, 16), 64uz);
            let base = @ptrCast(^mut T, raw.ptr + 32);
            let first = base - 1;
            let second = base - 2;
            *first = .{ 1, 10 };
            *second = .{ 2, 20 };
            let other = @sliceFromPtr(heap(64, 16), 64uz);
            let copy = @ptrCast(^mut T, other.ptr + 16);
            @memcpy(@sliceFromPtr(@ptrCast(^mut u8, copy), 16uz),
                    @sliceFromPtr(@ptrCast(^mut u8, first), 16uz));
            let gap = @intFromPtr(base) - @intFromPtr(second);
            return first.1 + second.1 * 100 + copy.1 * 10000 + @as(u64, @intCast(gap)) * 1000000;
        };
        const in_vector: i32 = @intCast(masked());
        const stored_vector: i32 = @intCast(vectors());
        const in_buckets: i64 = @intCast(buckets());
    )")};
    CHECK(run.int_value("in_vector") == 7'255);
    CHECK(run.int_value("stored_vector") == 39'255);
    CHECK(run.int_value("in_buckets") == 10 + 2'000 + 100'000 + 32'000'000);
}

TEST_CASE("A compile-time pointer moves within its memory") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const local = fn(): i32 {
            let mut a: [4]i32 = .{ 1, 2, 3, 4 };
            let p = ^mut a[0] + 3;
            let q = p - 2;
            *q = 20;
            return *p + a[1];
        };
        const heap_array = fn(): i32 {
            let p = @ptrCast(^mut i32, heap(16, 4));
            *(p + 3) = 5;
            return *(p + 3);
        };
        const moved: i32 = local();
        const in_heap: i32 = heap_array();
    )")};
    CHECK(run.int_value("moved") == 24);
    CHECK(run.int_value("in_heap") == 5);

    const auto codes{helpers::analysis_run{std::string{HEAP} + R"(
        const t = fn(): u8 {
            let raw = @sliceFromPtr(heap(8, 1), 8uz);
            let p = raw.ptr + 9;
            return *p;
        };
        const v = t();
    )"}
                         .codes()};
    CHECK(std::ranges::contains(codes, sema::error::COMPTIME_POINTER_OUT_OF_BOUNDS));
}

TEST_CASE("A heap block used as bytes becomes a global compile-time code reads through") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const table = fn(): []u32 {
            let raw = @sliceFromPtr(heap(24, 8), 24uz);
            let words = @ptrCast(^mut u32, raw.ptr + 8);
            for (0..4) |i| { *(words + i) = @intCast(i * 3); }
            raw[0] = 7;
            return @sliceFromPtr(words, 4uz);
        };
        const kept: []u32 = table();
        const third: i32 = @intCast(kept[2]);
    )")};
    CHECK(run.int_value("third") == 6);

    // A value has to sit where its alignment puts it to be a field of the global
    const auto codes{helpers::analysis_run{std::string{HEAP} + R"(
        const make = fn(): []u8 {
            let raw = @sliceFromPtr(heap(16, 8), 16uz);
            *@ptrCast(^mut u32, raw.ptr + 1) = 5;
            return raw;
        };
        const kept: []u8 = make();
    )"}
                         .codes()};
    CHECK(std::ranges::contains(codes, sema::error::COMPTIME_MISALIGNED_VALUE));
}

TEST_CASE("A known address into a constant global moves and reads at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const Tag = packed struct(u8) { low: u7, high: u1 };
        const tags = [4]Tag{
            @bitCast(@as(u8, 0xff)), @bitCast(@as(u8, 0x80)),
            @bitCast(@as(u8, 0x05)), @bitCast(@as(u8, 0xff)),
        };
        const words = [4]u32{ 10, 20, 30, 40 };
        const V = @Vector(4, u8);
        const bytes = fn(): u32 {
            let raw = @ptrCast(^u8, ^tags);
            let third = raw + 2;
            let back = third - 1;
            let lanes: V = @maskedLoad(raw, @splat(@Vector(4, bool), true), undefined);
            let group = *@ptrCast(^V, ^tags);
            return @as(u32, *third) * 1000000 + @as(u32, *back) * 1000 + lanes[3] + group[1];
        };
        const elements = fn(): u32 {
            let forward = ^words[1] + 2;
            let backward = ^words[3] - 3;
            let unmoved = ^words[2] - 0;
            return *forward * 10000 + *backward * 100 + *unmoved;
        };
        const in_bytes: i64 = @intCast(bytes());
        const in_elements: i64 = @intCast(elements());
    )")};
    CHECK(run.int_value("in_bytes") == (5 * 1'000'000) + (128 * 1'000) + 255 + 128);
    CHECK(run.int_value("in_elements") == (40 * 10'000) + (10 * 100) + 30);

    CHECK(helpers::raised(R"(
        const words = [4]u32{ 10, 20, 30, 40 };
        const t = fn(): u32 { let p = ^words[1] + 4; return *p; };
        const v = t();
    )",
                          sema::error::COMPTIME_POINTER_OUT_OF_BOUNDS));
}

TEST_CASE("A frozen byte-addressed block is read and moved through at compile time") {
    const auto run{helpers::analyze_accepted(std::string{HEAP} + R"(
        const T = struct { u32, u64 };
        const View = struct { ctrl: ^u8 };
        const make = fn(): View {
            let raw = @sliceFromPtr(heap(48, 16), 48uz);
            let ctrl = raw.ptr + 32;
            @memset(@sliceFromPtr(ctrl, 16uz), 0x11);
            *(@ptrCast(^mut T, ctrl) - 1) = .{ 7, 70 };
            *(@ptrCast(^mut T, ctrl) - 2) = .{ 8, 80 };
            return .{ .ctrl = ctrl };
        };
        const view = make();
        const field = fn(): u64 { return (@ptrCast(^T, view.ctrl) - 1).1; };
        const through = fn(): u64 { let r = @refFromPtr(@ptrCast(^T, view.ctrl) - 2); return r.1; };
        const byte = fn(): u8 { return *(view.ctrl + 3); };
        const in_field: i32 = @intCast(field());
        const in_reference: i32 = @intCast(through());
        const in_byte: i32 = byte();
    )")};
    CHECK(run.int_value("in_field") == 70);
    CHECK(run.int_value("in_reference") == 80);
    CHECK(run.int_value("in_byte") == 17);
}

TEST_CASE("A mutable slice of an array views it at compile time wherever it is stored") {
    const auto run{helpers::analyze_accepted(R"(
        const work = fn(): i32 {
            let mut a = [_]i32{ 1, 2 };
            let mut views = [_][]mut i32{&mut a};
            views[0][1] = 5;
            let mut one: [1][]mut i32 = undefined;
            one[0] = &mut a;
            one[0][0] = 3;
            return a[0] * 10 + a[1];
        };
        const got = work();
    )")};
    CHECK(run.int_value("got") == 35);

    CHECK(helpers::raised(R"(
        const work = fn(): bool {
            let mut a = [_]i32{1};
            let views = [_][]mut bool{&mut a};
            return views[0][0];
        };
        const got = work();
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A `&mut` capture walks an empty mutable slice at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const count = fn(items: []mut i32): i32 {
            let mut n: i32 = 7;
            for (items) |&mut item| {
                *item = 0;
                n += 1;
            }
            return n;
        };
        const none = fn(): i32 {
            let items: []mut i32 = &.{};
            return count(items);
        };
        const got = none();
    )")};
    CHECK(run.int_value("got") == 7);
}

TEST_CASE("Whether a copy of a constant is at an address isn't answered at compile time") {
    CHECK(helpers::raised(R"(
        const N = [_]i32{ 1, 2 };
        const same = N[0..2].ptr == ^N[0];
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        const N = [_]i32{ 1, 2 };
        const differ = ^N[0] != N[0..2].ptr;
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));

    // Where the first items differ, the two can't be one place
    helpers::expect_accepted(R"(
        const N = [_]i32{ 1, 2 };
        const M = [_]i32{ 3, 4 };
        comptime {
            @assert(!(N[..].ptr == ^M[0]));
            @assert(!(^M[0] == N[..].ptr));
            @assert(N[..].ptr != ^M[0]);
            @assert(^M[0] != N[..].ptr);
        }
    )");
    helpers::expect_accepted(R"(
        const N = [_]i32{ 1, 2 };
        const M = [_]i32{ 1, 2 };
        const p = ^N[0];
        comptime {
            @assert(p == ^N[0]);
            @assert(^N[0] != ^N[1]);
            @assert(^N[0] != ^M[0]);
        }
    )");
}

} // namespace ghoti::tests
