#include <algorithm>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

using sema::error;

auto rejects(std::string_view source, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(source, sema::diagnostic{code, std::pair{line, column}});
}

} // namespace

TEST_CASE("Plain data may cross threads, be shared, and outlive what made it") {
    helpers::expect_accepted(R"(
const Color = enum { red, green };
const Point = struct { x: i32, y: f64, on: bool, tint: Color };
const Shape = union(enum) { dot: Point, none: void };
comptime {
    for (.{ u8, i64, f32, bool, void, Color, Point, Shape, [4]Point, struct { u8, Point } }) |T| {
        @assert(@implements(T, builtin.Send));
        @assert(@implements(T, builtin.Sync));
        @assert(@implements(T, builtin.Owned));
    }
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A raw pointer never crosses a thread, and holds no borrow") {
    helpers::expect_accepted(R"(
const Node = struct { next: ^Node, value: i32 };
comptime {
    @assert(!@implements(^u8, builtin.Send));
    @assert(!@implements(^mut u8, builtin.Sync));
    @assert(@implements(^u8, !builtin.Send));
    @assert(@implements(^mut u8, !builtin.Sync));
    @assert(@implements(^u8, builtin.Owned));
    // What holds one is kept back by it, with no promise of its own
    @assert(!@implements(Node, builtin.Send));
    @assert(!@implements(Node, !builtin.Send));
    @assert(@implements(Node, builtin.Owned));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A borrow is as sendable as sharing or moving what it refers to, and is never owned") {
    helpers::expect_accepted(R"(
const Plain = struct { x: i32 };
const Cell = struct { p: ^mut i32 };
impl builtin.Send for Cell {}
comptime {
    @assert(@implements(&Plain, builtin.Send));
    @assert(@implements(&mut Plain, builtin.Send));
    @assert(@implements(&Plain, builtin.Sync));
    @assert(!@implements(&Plain, builtin.Owned));
    @assert(!@implements(&mut Plain, builtin.Owned));
    @assert(@implements([]u8, builtin.Send));
    @assert(@implements([]mut u8, builtin.Sync));
    @assert(!@implements([]u8, builtin.Owned));
    // `Cell` may move but not be shared, so only an exclusive borrow of it may move
    @assert(@implements(Cell, builtin.Send));
    @assert(!@implements(Cell, builtin.Sync));
    @assert(!@implements(&Cell, builtin.Send));
    @assert(@implements(&mut Cell, builtin.Send));
    @assert(!@implements(&mut Cell, builtin.Sync));
    @assert(!@implements(struct { &Plain, u8 }, builtin.Owned));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A written impl of either sign wins over what a type is made of") {
    helpers::expect_accepted(R"(
const Owner = struct { ptr: ^mut u8, len: usize };
impl builtin.Send for Owner {}
impl builtin.Sync for Owner {}

const Guard = struct { depth: u32 };
impl !builtin.Send for Guard {}

const Box = fn(comptime T: type): type { return struct { ptr: ^mut T }; };
impl(T: type) builtin.Send for Box(T) where T: builtin.Send {}

const Holder = struct { guard: Guard, n: u32 };
comptime {
    @assert(@implements(Owner, builtin.Send));
    @assert(@implements(Owner, builtin.Sync));
    @assert(!@implements(Guard, builtin.Send));
    @assert(@implements(Guard, !builtin.Send));
    @assert(@implements(Guard, builtin.Sync));
    @assert(@implements(Box(u8), builtin.Send));
    @assert(!@implements(Box(Guard), builtin.Send));
    @assert(!@implements(Box(u8), builtin.Sync));
    // A type holding one that never sends doesn't send either
    @assert(!@implements(Holder, builtin.Send));
    @assert(@implements(Holder, builtin.Sync));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("An impl written for a type decides its marker, where its `where` clause fails too") {
    helpers::expect_accepted(R"(
const Box = fn(comptime T: type): type { return struct { ptr: ^mut T }; };
impl(T: type) builtin.Owned for Box(T) where T: builtin.Owned {}

const Wrap = fn(comptime T: type): type { return struct { n: u32 }; };
impl(T: type) builtin.Send for Wrap(T) where T: builtin.Send {}
impl(T: type) !builtin.Sync for Wrap(T) where T: builtin.Send {}

comptime {
    @assert(@implements(Box(u8), builtin.Owned));
    // A pointer is owned, but the impl asks more of what it points to
    @assert(!@implements(Box(&u8), builtin.Owned));
    @assert(@implements(Wrap(u8), builtin.Send));
    @assert(!@implements(Wrap(^u8), builtin.Send));
    // A negative impl that doesn't hold leaves a plain no
    @assert(!@implements(Wrap(^u8), builtin.Sync));
    @assert(!@implements(Wrap(^u8), !builtin.Sync));
    @assert(@implements(Wrap(u8), !builtin.Sync));
}
pub const main = fn(): i32 { return 0; };
)");

    rejects(R"(
const Box = fn(comptime T: type): type { return struct { ptr: ^mut T }; };
impl(T: type) builtin.Owned for Box(T) where T: builtin.Owned {}
const keep = fn(comptime T: type, x: T): void where T: builtin.Owned { _ = x; };
pub const main = fn(): i32 {
    let b: Box(&i32) = .{ .ptr = nullptr };
    keep(Box(&i32), b);
    return 0;
};
)",
            error::UNMET_BOUND,
            6,
            8);
}

TEST_CASE("A closure is what its captures make it") {
    helpers::expect_accepted(R"(
const check = fn(f: auto, comptime send: bool, comptime owned: bool): void {
    comptime {
        @assert(@implements(@TypeOf(f), builtin.Send) == send);
        @assert(@implements(@TypeOf(f), builtin.Owned) == owned);
    }
};
pub const main = fn(): i32 {
    let n: i32 = 1;
    let mut total: i32 = 0;
    let raw: ^i32 = ^n;
    check(fn(): i32 |n| { return n; }, true, true);
    check(fn(): i32 |&n| { return n; }, true, false);
    check(fn(): void |&mut total| { total += 1; }, true, false);
    check(fn(): i32 |raw| { return *raw; }, false, true);
    check(fn(): i32 { return 2; }, true, true);
    return total;
};
)");
}

TEST_CASE("A function value crosses threads unless it is erased") {
    helpers::expect_accepted(R"(
const plain = fn(x: i32): i32 { return x; };
const Thin = fn(x: i32): i32;
const Foreign = extern fn(x: i32): i32;
const Erased = dyn Fn(x: i32): i32;
comptime {
    @assert(@implements(@TypeOf(plain), builtin.Send));
    @assert(@implements(Thin, builtin.Send));
    @assert(@implements(Thin, builtin.Owned));
    @assert(@implements(Thin, builtin.Copy));
    @assert(@implements(Foreign, builtin.Send));
    @assert(!@implements(Erased, builtin.Send));
    @assert(!@implements(Erased, builtin.Owned));
}
pub const main = fn(): i32 { return plain(0); };
)");
}

TEST_CASE("A `dyn` object has a marker only when its interface requires it") {
    helpers::expect_accepted(R"(
const Task = interface : builtin.Send { pub const run = fn(&self): i32; };
const Loose = interface { pub const run = fn(&self): i32; };
comptime {
    @assert(@implements(dyn Task, builtin.Send));
    @assert(!@implements(dyn Task, builtin.Sync));
    @assert(!@implements(dyn Loose, builtin.Send));
}
pub const main = fn(): i32 { return 0; };
)");
}

TEST_CASE("A generator's frame is what it keeps across a yield") {
    helpers::expect_accepted(R"(
const counts = gen fn(n: u32): u32 {
    for (0..n) |i| { yield @intCast(i); }
};
const walks = gen fn(p: ^u32): u32 {
    yield *p;
    yield *p + 1;
};
pub const main = fn(): i32 {
    let mut value: u32 = 3;
    let a = counts(2);
    let b = walks(^value);
    comptime {
        @assert(@implements(@TypeOf(a), builtin.Send));
        @assert(!@implements(@TypeOf(b), builtin.Send));
    }
    return 0;
};
)");
}

TEST_CASE(
    "A bound on a marker is checked like any bound, and a type parameter has only its bounds") {
    SECTION("an argument that can't cross") {
        rejects(R"(
const run = fn(f: impl builtin.Send): void { _ = f; };
pub const main = fn(): i32 {
    let n: i32 = 1;
    run(^n);
    return 0;
};
)",
                error::UNSATISFIED_BOUND,
                4,
                8);
    }

    SECTION("a borrow where an owned value is asked") {
        rejects(R"(
const keep = fn(comptime T: type, x: T): void where T: builtin.Owned { _ = x; };
pub const main = fn(): i32 {
    let n: i32 = 1;
    keep(&i32, &n);
    return 0;
};
)",
                error::UNMET_BOUND,
                4,
                8);
    }

    SECTION("a type parameter bounded by a marker, and one that isn't") {
        helpers::expect_accepted(R"(
const run = fn(f: impl builtin.Send): void { _ = f; };
const forward = fn(comptime T: type, x: T): void where T: builtin.Send { run(move x); };
pub const main = fn(): i32 { forward(i32, 1); return 0; };
)");
        rejects(R"(
const Show = interface { pub const show = fn(&self): i32 { return 1; }; };
const run = fn(f: impl builtin.Send): void { _ = f; };
const forward = fn(comptime T: type, x: T): void where T: Show { run(x); };
pub const main = fn(): i32 { return 0; };
)",
                error::BODY_EXCEEDS_BOUNDS,
                3,
                68);
    }
}

TEST_CASE("An interface can require a marker of its implementers") {
    helpers::expect_accepted(R"(
const Task = interface : builtin.Send { pub const run = fn(&self): i32; };
const Job = struct { n: i32 };
impl Task for Job { pub const run = fn(&self): i32 { return self.n; }; }
pub const main = fn(): i32 { return (Job{ .n = 0 }).run(); };
)");
    rejects(R"(
const Task = interface : builtin.Send { pub const run = fn(&self): i32; };
const Job = struct { p: ^i32 };
impl Task for Job { pub const run = fn(&self): i32 { return *self.p; }; }
pub const main = fn(): i32 { return 0; };
)",
            error::MISSING_REQUIRED_IMPL,
            3,
            0);
}

} // namespace ghoti::tests
