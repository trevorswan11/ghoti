#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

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

TEST_CASE("Writing a field or an element reads nothing and defines nothing") {
    helpers::expect_accepted(R"(
const P = struct { a: i32, b: i32 };
pub const f = fn(): i32 {
    let mut p: P = undefined;
    p.a = 40;
    p.b = 2;
    let mut buf: [3]i32 = undefined;
    buf[0] = 1;
    return p.a + p.b + buf[0];
};
)");

    rejects_read(R"(
const P = struct { a: i32, b: i32 };
pub const f = fn(): P {
    let mut p: P = undefined;
    p.a = 40;
    p.b = 2;
    return p;
};
)",
                 6,
                 11);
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

} // namespace ghoti::tests
