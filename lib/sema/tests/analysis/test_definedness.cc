#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

auto rejects_read(std::string_view source, usize line, usize column) -> void {
    helpers::expect_diagnostics(
        source, sema::diagnostic{sema::error::READ_OF_UNDEFINED, std::pair{line, column}});
}

} // namespace

TEST_CASE("Reading a local declared `undefined` before it is assigned is an error") {
    rejects_read(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    return x;
};
)",
                 3,
                 11);

    rejects_read(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    x += 1;
    return 0;
};
)",
                 3,
                 4);

    rejects_read(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let x: i32 = undefined;
    take(x);
};
)",
                 4,
                 8);
}

TEST_CASE("An assignment to the whole local defines it, and `= undefined` undoes that") {
    helpers::expect_accepted(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    x = 4;
    return x;
};
)");

    rejects_read(R"(
pub const f = fn(): i32 {
    let mut x: i32 = 1;
    x = undefined;
    return x;
};
)",
                 4,
                 11);

    helpers::expect_accepted(R"(
const U = undefined;
pub const f = fn(): i32 {
    let mut x: i32 = U;
    x = U;
    x = 3;
    return x;
};
)");
}

TEST_CASE("A read needs every path to it to define the local") {
    helpers::expect_accepted(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; } else { x = 2; }
    return x;
};
)");

    rejects_read(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; }
    return x;
};
)",
                 4,
                 11);

    helpers::expect_accepted(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; } else { return 0; }
    return x;
};
)");

    helpers::expect_accepted(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; } else { @panic("no value"); }
    return x;
};
)");

    helpers::expect_accepted(R"(
pub const f = fn(n: i32): i32 {
    let mut x: i32 = undefined;
    match (n) {
        0 => { x = 1; },
        1 => { x = 2; },
        _ => { x = 3; },
    }
    return x;
};
)");

    rejects_read(R"(
pub const f = fn(n: i32): i32 {
    let mut x: i32 = undefined;
    match (n) {
        0 => { x = 1; },
        _ => {},
    }
    return x;
};
)",
                 7,
                 11);

    helpers::expect_accepted(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    let ok = c and blk: { x = 1; break :blk true; };
    if (ok) { return 1; }
    x = 2;
    return x;
};
)");
}

TEST_CASE("A compile-time condition leaves only the arm it takes") {
    helpers::expect_accepted(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    if comptime (@sizeOf(usize) > 0) { x = 1; }
    return x;
};
)");

    rejects_read(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    if comptime (@sizeOf(usize) == 0) { x = 1; }
    return x;
};
)",
                 4,
                 11);
}

TEST_CASE("A loop's body may not run, and a `break` carries its own state out") {
    rejects_read(R"(
pub const f = fn(n: usize): i32 {
    let mut x: i32 = undefined;
    for (0..n) |_| { x = 1; }
    return x;
};
)",
                 4,
                 11);

    rejects_read(R"(
pub const f = fn(n: usize): i32 {
    let mut x: i32 = undefined;
    let mut i: usize = 0;
    while (i < n) : (i += 1) { x = 1; }
    return x;
};
)",
                 5,
                 11);

    helpers::expect_accepted(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    while (true) {
        x = 4;
        break;
    }
    return x;
};
)");

    rejects_read(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    while (true) {
        if (c) { break; }
        x = 4;
        break;
    }
    return x;
};
)",
                 8,
                 11);

    // The second iteration reads what the first one left undefined
    rejects_read(R"(
pub const f = fn(n: usize): i32 {
    let mut x: i32 = 0;
    let mut sum: i32 = 0;
    for (0..n) |_| {
        sum += x;
        x = undefined;
    }
    return sum;
};
)",
                 5,
                 15);

    helpers::expect_accepted(R"(
pub const f = fn(n: usize): i32 {
    let mut x: i32 = undefined;
    let mut sum: i32 = 0;
    for (0..n) |i| {
        if (i == 0) { continue; }
        x = 2;
        sum += x;
    }
    return sum;
};
)");
}

TEST_CASE("A `defer` reads the local where it runs, not where it is written") {
    rejects_read(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(c: bool): void {
    let mut x: i32 = undefined;
    defer take(x);
    if (c) { return; }
    x = 1;
};
)",
                 4,
                 15);

    helpers::expect_accepted(R"(
const take = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let mut x: i32 = undefined;
    x = 1;
    defer take(x);
};
)");
}

TEST_CASE("Writing every field of a struct defines it") {
    helpers::expect_accepted(R"(
const P = struct { a: i32, b: i32 };
pub const f = fn(): P {
    let mut p: P = undefined;
    p.a = 40;
    p.b = 2;
    return p;
};
)");
}

TEST_CASE("Writing every element of an array at a known index defines it") {
    helpers::expect_accepted(R"(
const Pt = struct { x: i32, y: i32 };
pub const f = fn(): [3]i32 {
    let mut a: [3]i32 = undefined;
    a[0] = 1;
    a[1] = 2;
    a[2] = 3;
    return a;
};
pub const g = fn(): [2]Pt {
    let mut pts: [2]Pt = undefined;
    pts[0] = .{ .x = 0, .y = 0 };
    pts[1].x = 1;
    pts[1].y = pts[1].x;
    return pts;
};
)");

    const auto found{helpers::analysis_diagnostics(R"(
pub const f = fn(c: bool): [4]i32 {
    let mut a: [4]i32 = undefined;
    a[0] = 1;
    a[3] = 4;
    if (c) { a[1] = 2; }
    return a;
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_message().value_or("") ==
          "'a' is read here, but not every path to it writes `[1]`, `[2]`");
}

TEST_CASE("A `for` over `0..len` that writes each element first fills the array") {
    helpers::expect_accepted(R"(
const P = struct { n: i32, cells: [4]i32 };
pub const f = fn(): [4]i32 {
    let mut a: [4]i32 = undefined;
    for (0..a.len) |i| { a[i] = @intCast(i); }
    return a;
};
pub const g = fn(): P {
    let mut p: P = undefined;
    p.n = 4;
    for (0..4) |i| {
        p.cells[i] = 0;
        if (i == 2) continue;
    }
    return p;
};
)");

    // Too short a range, a write after a branch, and a `break` each leave elements unwritten
    rejects_read(R"(
pub const f = fn(): [4]i32 {
    let mut a: [4]i32 = undefined;
    for (0..3) |i| { a[i] = 0; }
    return a;
};
)",
                 4,
                 11);
    rejects_read(R"(
pub const f = fn(c: bool): [4]i32 {
    let mut a: [4]i32 = undefined;
    for (0..4) |i| {
        if (c) continue;
        a[i] = 0;
    }
    return a;
};
)",
                 7,
                 11);
    rejects_read(R"(
pub const f = fn(c: bool): [4]i32 {
    let mut a: [4]i32 = undefined;
    for (0..4) |i| {
        a[i] = 0;
        if (c) break;
    }
    return a;
};
)",
                 7,
                 11);
}

TEST_CASE("A `for` that counts from 0 beside what it walks fills an array too (#1711)") {
    helpers::expect_accepted(R"(
pub const from_slice = fn(v: []u8): [3]u8 {
    let mut o: [3]u8 = undefined;
    for (v, 0..) |x, i| { o[i] = x; }
    return o;
};
pub const from_array = fn(v: &[3]u8): [3]u8 {
    let mut o: [3]u8 = undefined;
    for (*v, 0..) |x, i| { o[i] = x; }
    return o;
};
pub const from_range = fn(): [3]u8 {
    let mut o: [3]u8 = undefined;
    for (5..8, 0..) |x, i| { o[i] = @intCast(x); }
    return o;
};
const sized = fn(comptime N: usize, v: []u8): [N]u8 {
    let mut o: [N]u8 = undefined;
    for (v, 0..) |x, i| { o[i] = x; }
    return o;
};
pub const run = fn(v: []u8): u8 { return sized(3, v)[2]; };
)");

    // What it walks is shorter, or its count starts later
    rejects_read(R"(
pub const f = fn(v: &[2]u8): [3]u8 {
    let mut o: [3]u8 = undefined;
    for (*v, 0..) |x, i| { o[i] = x; }
    return o;
};
)",
                 4,
                 11);
    rejects_read(R"(
pub const f = fn(v: []u8): [3]u8 {
    let mut o: [3]u8 = undefined;
    for (v, 1..) |x, i| { o[i] = x; }
    return o;
};
)",
                 4,
                 11);
}

TEST_CASE("An array written at a runtime index anywhere is tracked whole, as before") {
    // Knuth division in compiler_rt fills its limbs this way, and its reads stay unchecked
    helpers::expect_accepted(R"(
pub const f = fn(n: usize, k: usize): i32 {
    let mut un: [8]i32 = undefined;
    un[0] = 1;
    let mut i = n;
    while (i > 0) : (i -= 1) { un[i] = 2; }
    return un[k] + un[3];
};
)");

    // Element writes still define nothing for an array tracked whole
    rejects_read(R"(
pub const f = fn(k: usize): [4]i32 {
    let mut a: [4]i32 = undefined;
    a[k] = 1;
    return a;
};
)",
                 4,
                 11);
}

TEST_CASE("A huge array written at known indices costs only what is written") {
    helpers::expect_accepted(R"(
const X: u8 = comptime blk: {
    let mut big: [4294967296]u8 = undefined;
    big[7] = 1;
    big[4294967295] = 2;
    break :blk big[7] + big[4294967295];
};
pub const f = fn(): u8 { return X; };
)");

    rejects_read(R"(
const X: u8 = comptime blk: {
    let mut big: [4294967296]u8 = undefined;
    big[7] = 1;
    break :blk big[8];
};
pub const f = fn(): u8 { return X; };
)",
                 4,
                 18);
}

TEST_CASE("A loop capture is not a known index, even when the loop runs at compile time") {
    helpers::expect_accepted(R"(
const X: u32 = comptime blk: {
    let mut acc: [8]u32 = undefined;
    for (0..8) |i| { acc[i] = @intCast(i * i); }
    let mut k: usize = 0;
    while (k < 8) : (k += 1) { acc[k] += 1; }
    break :blk acc[7] + acc[3];
};
pub const f = fn(): u32 { return X; };
)");
}

TEST_CASE("An element read needs that element, or every element at a runtime index") {
    helpers::expect_accepted(R"(
pub const f = fn(k: usize): i32 {
    let mut a: [3]i32 = undefined;
    a[0] = 1;
    let first = a[0];
    a[1] = first;
    a[2] = 3;
    return a[k];
};
pub const g = fn(k: usize): u8 {
    let mut buf: [8]u8 = undefined;
    buf[k] = 1;
    return buf[k];
};
)");

    rejects_read(R"(
pub const f = fn(): i32 {
    let mut a: [3]i32 = undefined;
    a[0] = 1;
    return a[1];
};
)",
                 4,
                 12);

    const auto found{helpers::analysis_diagnostics(R"(
pub const f = fn(k: usize): i32 {
    let mut a: [3]i32 = undefined;
    a[0] = 1;
    return a[k];
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_message().value_or("") ==
          "'a[_]' reads an element at a runtime index, but not every path to it writes `[1]`, "
          "`[2]`");
}

TEST_CASE("Nested fields, a whole field and a `&mut` borrow or method of a field each count") {
    helpers::expect_accepted(R"(
const In = struct {
    a: i32,
    b: i32,
    pub const fill = fn(&mut self): void { self.a = 1; self.b = 2; };
};
const P = struct { x: i32, y: In, z: In, w: In };
const set = fn(v: &mut In): void { v.a = 0; v.b = 0; };
pub const f = fn(): P {
    let mut p: P = undefined;
    p.x = 1;
    p.y.a = 2;
    p.y.b = 3;
    p.z = .{ .a = 4, .b = 5 };
    p.w.fill();
    return p;
};
pub const g = fn(): P {
    let mut p: P = undefined;
    p.x = 1;
    set(&mut p.y);
    set(&mut p.z);
    set(&mut p.w);
    return p;
};
)");
}

TEST_CASE("Writing or mutably borrowing a field by a computed name defines the struct") {
    constexpr std::string_view filled{R"(
const P = struct {{ a: i32, b: i32 }};
const fill = fn(slot: &mut i32): void {{ slot = 1; }};
const made = fn(comptime name: []u8): i32 {{
    let mut p: P = undefined;
    {}
    return @field(p, name);
}};
pub const f = fn(): i32 {{ return made("a"); }};
)"};
    helpers::expect_accepted(fmt::format(filled, "@field(p, name) = 1;"));
    helpers::expect_accepted(fmt::format(filled, "@field(p, name) = if (name.len > 0) 1 else 2;"));
    helpers::expect_accepted(fmt::format(filled, "fill(&mut @field(p, name));"));

    // A `&` to it writes nothing, so a read by value still finds none
    rejects_read(fmt::format(filled, "_ = &@field(p, name);"), 6, 18);
}

TEST_CASE("A struct with more than 64 leaf fields is still defined field by field") {
    // 72 leaves, so `.c.z` lands in the second word of the set
    constexpr std::string_view TYPES{R"(
const Eight = struct { f0: i32, f1: i32, f2: i32, f3: i32, f4: i32, f5: i32, f6: i32, f7: i32 };
const Mid = struct { x: Eight, y: Eight, z: Eight };
const Big = struct { a: Mid, b: Mid, c: Mid };
const eight = fn(): Eight { return .{ .f0 = 0, .f1 = 1, .f2 = 2, .f3 = 3, .f4 = 4, .f5 = 5, .f6 = 6, .f7 = 7 }; };
const mid = fn(): Mid { return .{ .x = eight(), .y = eight(), .z = eight() }; };
)"};
    constexpr std::string_view FILL{R"(
    let mut p: Big = undefined;
    p.a = mid();
    p.b = mid();
    p.c.x = eight();
    p.c.y = eight();
    p.c.z.f0 = 0;
    p.c.z.f1 = 1;
    p.c.z.f2 = 2;
    p.c.z.f3 = 3;
    p.c.z.f4 = 4;
    p.c.z.f5 = 5;
    p.c.z.f6 = 6;)"};

    helpers::expect_accepted(fmt::format(
        "{}pub const f = fn(): Big {{{}\n    p.c.z.f7 = 7;\n    return p;\n}};\n", TYPES, FILL));

    const auto found{helpers::analysis_diagnostics(
        fmt::format("{}pub const f = fn(): Big {{{}\n    return p;\n}};\n", TYPES, FILL))};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_message().value_or("") ==
          "'p' is read here, but not every path to it writes `.c.z.f7`");
}

TEST_CASE("A field written on only some paths leaves the struct undefined") {
    rejects_read(R"(
const P = struct { a: i32, b: i32 };
pub const f = fn(c: bool): P {
    let mut p: P = undefined;
    p.a = 1;
    if (c) { p.b = 2; }
    return p;
};
)",
                 6,
                 11);

    helpers::expect_accepted(R"(
const P = struct { a: i32, b: i32 };
pub const f = fn(c: bool): P {
    let mut p: P = undefined;
    if (c) { p.a = 1; } else { p.a = 2; }
    for (0..3) |_| { p.b = 0; }
    p.b = 0;
    return p;
};
)");
}

TEST_CASE("A read of a struct missing fields names them") {
    const auto found{helpers::analysis_diagnostics(R"(
const In = struct { a: i32, b: i32 };
const P = struct { x: i32, y: In };
pub const f = fn(c: bool): P {
    let mut p: P = undefined;
    p.y.a = 1;
    if (c) { p.x = 2; }
    return p;
};
)")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_message().value_or("") ==
          "'p' is read here, but not every path to it writes `.x`, `.y.b`");
}

TEST_CASE("Reading a field by value needs that field written, and its siblings don't matter") {
    helpers::expect_accepted(R"(
const In = struct { a: i32, b: [4]i32 };
const P = struct { x: i32, y: In };
pub const f = fn(): usize {
    let mut p: P = undefined;
    p.x = 1;
    p.y.a = p.x + 1;
    _ = &p.y.b;
    return p.y.b.len + @intCast(p.y.a);
};
)");

    rejects_read(R"(
const P = struct { x: i32, y: i32 };
pub const f = fn(): i32 {
    let mut p: P = undefined;
    p.x = 1;
    return p.y;
};
)",
                 5,
                 12);
}

TEST_CASE("A mutable borrow of an undefined local defines it") {
    helpers::expect_accepted(R"(
const P = struct { a: i32, b: i32 };
const init = fn(p: &mut P): void { p.a = 1; p.b = 2; };
const fill = fn(bytes: []mut u8): void { _ = bytes; };
const set = fn(at: ^mut i32): void { at[0] = 3; };
pub const f = fn(): i32 {
    let mut p: P = undefined;
    init(&mut p);
    let q = p;

    let mut buf: [8]u8 = undefined;
    fill(buf[0..]);
    let copy = buf;

    let mut n: i32 = undefined;
    set(^mut n);
    return q.a + n + @intCast(i32, copy.len);
};
)");

    rejects_read(R"(
const P = struct { a: i32, b: i32 };
const peek = fn(p: &P): void { _ = p; };
pub const f = fn(): P {
    let mut p: P = undefined;
    peek(&p);
    return p;
};
)",
                 6,
                 11);
}

TEST_CASE("A method call defines, reads or leaves its receiver by how it takes `self`") {
    constexpr std::string_view COUNTER{R"(
const Counter = struct {
    n: i32,

    pub const reset = fn(&mut self): void { self.n = 0; };
    pub const peek = fn(&self): void { _ = self; };
    pub const get = fn(self): i32 { return self.n; };
};
)"};

    helpers::expect_accepted(fmt::format(R"({}
pub const f = fn(): Counter {{
    let mut c: Counter = undefined;
    c.reset();
    return c;
}};
)",
                                         COUNTER));

    helpers::expect_diagnostics(
        fmt::format(R"({}
pub const f = fn(): i32 {{
    let mut c: Counter = undefined;
    c.peek();
    return c.get();
}};
)",
                    COUNTER),
        sema::diagnostic{sema::error::READ_OF_UNDEFINED, std::pair{12UZ, 16UZ}});
}

TEST_CASE("A closure reads what it copies and defines what it captures to write") {
    rejects_read(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    let get = fn(): i32 { return x; };
    return get();
};
)",
                 3,
                 14);

    helpers::expect_accepted(R"(
pub const f = fn(): i32 {
    let mut x: i32 = undefined;
    let set = fn(): void |&mut x| { x = 5; };
    set();
    return x;
};
)");
}

TEST_CASE("A `for` over an undefined array defines it only when it captures by `&mut`") {
    helpers::expect_accepted(R"(
pub const f = fn(): [4]u8 {
    let mut out: [4]u8 = undefined;
    for (out, 0..) |&mut slot, i| { slot = @truncate(i); }
    return out;
};
)");

    rejects_read(R"(
pub const f = fn(): u8 {
    let mut out: [4]u8 = undefined;
    let mut sum: u8 = 0;
    for (out) |item| { sum += item; }
    return sum;
};
)",
                 4,
                 9);
}

TEST_CASE("A memory builtin defines its destination and reads its source") {
    helpers::expect_accepted(R"(
pub const f = fn(): [4]u8 {
    let mut out: [4]u8 = undefined;
    @memset(out, 0);
    return out;
};
)");

    rejects_read(R"(
pub const f = fn(): [4]u8 {
    let mut from: [4]u8 = undefined;
    let mut out: [4]u8 = undefined;
    @memcpy(out, from);
    return out;
};
)",
                 4,
                 17);
}

TEST_CASE("A path that ends in a call that never returns leaves nothing undefined") {
    helpers::expect_accepted(R"(
const stop = fn(): noreturn { @panic("stop"); };
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; } else { stop(); }
    return x;
};
)");
}

TEST_CASE("A literal with `undefined` parts defines the whole local") {
    helpers::expect_accepted(R"(
const P = struct { a: i32, b: [4]i32 };
pub const f = fn(): P {
    let mut p: P = .{ .a = 1, .b = undefined };
    p.b[0] = 2;
    let mut parts: [4]i32 = @splat(undefined);
    parts[0] = p.a;
    p.b = parts;
    return p;
};
)");
}

TEST_CASE("An inline assembly output defines the local it writes") {
    helpers::expect_accepted(R"(
pub const f = fn(a: u64): u64 {
    let mut out: u64 = undefined;
    asm {
        template: "mov %1, %0",
        outputs: ("=r" = out),
        inputs: ("r" = a),
    };
    return out;
};
)");
}

TEST_CASE("`_ = x` on an undefined local reads nothing") {
    helpers::expect_accepted(R"(
pub const f = fn(): void {
    let mut x: i32 = undefined;
    _ = x;
};
)");
}

TEST_CASE("A read of an undefined local points back at what left it undefined") {
    const auto diagnostics{helpers::analysis_diagnostics(R"(
pub const f = fn(c: bool): i32 {
    let mut x: i32 = undefined;
    if (c) { x = 1; }
    return x;
};
)")};
    REQUIRE(diagnostics.errors.size() == 1);
    const auto& notes{diagnostics.errors.begin()->get_notes()};
    REQUIRE(notes.size() == 1);
    CHECK(notes.front().text == "'x' is declared `undefined` here");
    REQUIRE(notes.front().at);
    CHECK(notes.front().at->span.start.line == 2);
}

TEST_CASE("A module-level compile-time block that reads an undefined local says so") {
    rejects_read(R"(
const A: i32 = comptime blk: {
    let x: i32 = undefined;
    break :blk x + 1;
};
pub const f = fn(): i32 { return A; };
)",
                 3,
                 15);

    rejects_read(R"(
const Box = struct { v: i32 };
const take = fn(b: Box): i32 { return b.v; };
const B: i32 = comptime blk: {
    let b: Box = .{ .v = 41 };
    let n = take(move b);
    break :blk n + b.v;
};
pub const f = fn(): i32 { return B; };
)",
                 6,
                 20);
}

TEST_CASE("A test's body is checked for undefined reads and uses after a move (#1468)") {
    rejects_read(R"(
test "undefined read" {
    let x: i32 = undefined;
    _ = x + 1;
}
)",
                 3,
                 8);

    rejects_read(R"(
const H = struct { v: i32 };
test "use after move" {
    let h = H{ .v = 1 };
    let a = move h;
    _ = a;
    _ = h.v;
}
)",
                 6,
                 9);
}

TEST_CASE("A test that names its subject, or sits in an aggregate, has its body checked") {
    rejects_read(R"(
const twice = fn(n: i32): i32 { return n * 2; };
test twice "of an undefined" {
    let x: i32 = undefined;
    _ = twice(x);
}
)",
                 4,
                 13);

    rejects_read(R"(
const H = struct {
    v: i32,

    test "nested" {
        let x: i32 = undefined;
        _ = x + 1;
    }
};
)",
                 6,
                 12);
}

TEST_CASE("A test's body that assigns before it reads is accepted") {
    helpers::expect_accepted(R"(
const H = struct { v: i32 };
test "assigned" {
    let mut x: i32 = undefined;
    x = 1;
    let mut h = H{ .v = x };
    let a = move h;
    h = H{ .v = a.v };
    _ = h.v;
}
)");
}

TEST_CASE("A body that is the first to use `?` on a type is checked like any other") {
    // Each body unwraps a type of its own, so each resolves it for the first time
    const auto* body{GENERATE(R"(
    let x: i32 = undefined;
    eat(x);
)",
                              R"(
    let x: i32 = 1;
    eat(move x);
    eat(x);
)",
                              R"(
    let x: Handle = .{ .v = 1 };
    take(x);
)")};
    const auto  code{GENERATE_COPY(values(
        {std::string_view{"if (may(c)? == 2) return .none;"}, std::string_view{"_ = may(c)?;"}}))};
    CAPTURE(body, code);
    const auto diagnostics{helpers::analysis_diagnostics(fmt::format(R"(
@[move_only] const Handle = struct {{ v: i32 }};
const eat = fn(v: i32): void {{ _ = v; }};
const take = fn(h: Handle): void {{ _ = h.v; }};
const may = fn(c: bool): builtin.Option(i32) {{ if (c) return .none; return .some(1); }};
pub const f = fn(c: bool): builtin.Option(i32) {{
    {1}
    {0}
    return .some(1);
}};
pub const g = fn(c: bool): builtin.Option(i32) {{
    {0}
    {1}
    return .some(1);
}};
)",
                                                                     body,
                                                                     code))};
    CHECK(diagnostics.errors.size() == 2);
}

TEST_CASE("Moving a local that was never written is a read of it") {
    rejects_read(R"(
const eat = fn(v: i32): void { _ = v; };
pub const f = fn(): void {
    let mut x: i32 = undefined;
    eat(move x);
};
)",
                 4,
                 8);
}

TEST_CASE("What an `unroll for` writes is written after it") {
    helpers::expect_accepted(R"(
const P = struct { a: i32, b: i32 };
const eat = fn(p: P): i32 { return p.a + p.b; };
pub const f = fn(from: &P): i32 {
    let mut p: P = undefined;
    unroll for (@typeInfo(P).struct.fields) |field| {
        @field(p, field.name) = @field(from, field.name);
    }
    return eat(move p);
};
)");
}

TEST_CASE("A `for` fills an array only when everything it walks is long enough") {
    const std::string_view loop{GENERATE("for (*a, *b, 0..) |x, y, i| { o[i] = x + y; }",
                                         "for (*b, 0..3) |y, i| { o[i] = y; }",
                                         "for (v, 5..7, 0..) |x, _, i| { o[i] = x; }")};
    CAPTURE(loop);
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME,
               fmt::format("pub const f = fn(a: &[3]u8, b: &[2]u8, v: []u8): [3]u8 {{\n    let mut "
                           "o: [3]u8 = undefined;\n    {}\n    _ = a; _ = b; _ = v;\n    return "
                           "o;\n}};\n",
                           loop));
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()->get_error() == sema::error::READ_OF_UNDEFINED);
}

TEST_CASE("A `for` fills an array beside a constant, a string or a range of its length") {
    const std::string_view walked{GENERATE("KNOWN", "\"abc\"", "5u8..=7u8", "8u8..5u8")};
    CAPTURE(walked);
    helpers::expect_accepted(
        fmt::format("const KNOWN: [3]u8 = .{{ 1, 2, 3 }};\npub const f = fn(): [3]u8 {{\n    let "
                    "mut o: [3]u8 = undefined;\n    for ({}, 0..) |x, i| {{ o[i] = @intCast(x); "
                    "}}\n    return o;\n}};\npub const k = fn(): u8 {{ return KNOWN[0]; }};\n",
                    walked));
}

} // namespace ghoti::tests
