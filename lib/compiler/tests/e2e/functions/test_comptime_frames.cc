#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// An executor polling on the thread it runs on, and a future pending once before it's ready
constexpr std::string_view EXECUTOR{R"(
    const set_woken = fn(ctx: ^mut opaque) callconv(.c): void {
        let woken = @ptrCast(^mut bool, ctx);
        *woken = true;
    };
    const run = fn(future: auto): auto {
        let mut running = future;
        let mut woken = false;
        let mut cx: builtin.Context = .{
            .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut woken), .wake_fn = set_woken },
        };
        loop {
            woken = false;
            match (running.poll(&mut cx)) {
                .ready(|out|) => return out,
                .pending => {},
            }
        }
    };
    const Once = struct { done: bool = false };
    impl builtin.Future for Once {
        const Output = void;
        pub const poll = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(void) {
            if (self.done) return .ready;
            self.done = true;
            cx.waker.wake();
            return .pending;
        };
        pub const poll_cancel = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(void)) {
            _ = cx;
            return .ready(if (self.done) .some else .none);
        };
    }
)"};

[[nodiscard]] auto with_executor(std::string_view program) -> std::string {
    return fmt::format("{}\n{}", EXECUTOR, program);
}

constexpr std::string_view COUNT_TO{R"(
    const count_to = gen fn(n: u32): u32 {
        let mut i: u32 = 0;
        while (i < n) {
            yield i;
            i += 1;
        }
    };
    const sum_of = fn(n: u32): u32 {
        let mut g = count_to(n);
        let mut total: u32 = 0;
        while (g.next()) |v| { total += v; }
        return total;
    };
)"};

} // namespace

TEST_CASE("A generator runs at compile time, stepped by `next` until it gives `.none`") {
    CHECK(helpers::compile_and_run(fmt::format(R"(
        {}
        const SUM: u32 = sum_of(5);
        pub const main = fn(): i32 {{ return @intCast(i32, SUM); }};
    )",
                                               COUNT_TO)) == 10);
}

TEST_CASE("A generator gives the same values at compile time as at runtime") {
    CHECK(helpers::compile_and_run(fmt::format(R"(
        {}
        const AT_COMPTIME: u32 = sum_of(9);
        pub const main = fn(): i32 {{
            let at_runtime = sum_of(9);
            return if (at_runtime == AT_COMPTIME) @intCast(i32, at_runtime) else 0;
        }};
    )",
                                               COUNT_TO)) == 36);
}

TEST_CASE("`deinit` at compile time runs the defers pending at the `yield`") {
    CHECK(helpers::compile_and_run(R"(
        const guarded = gen fn(cleaned: &mut u32): u32 {
            defer cleaned += 1;
            yield 1;
            yield 2;
        };
        const first_only = fn(): u32 {
            let mut cleaned: u32 = 0;
            let mut g = guarded(&mut cleaned);
            let v = g.next().unwrap();
            g.deinit();
            return v + cleaned * 10;
        };
        const GOT: u32 = first_only();
        pub const main = fn(): i32 { return @intCast(i32, GOT); };
    )") == 11);
}

TEST_CASE("A generic generator drives another at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const each = gen fn(comptime T: type, items: []T): T {
            for (items) |x| { yield x; }
        };
        const doubled = gen fn(items: []u32): u32 {
            let mut inner = each(u32, items);
            while (inner.next()) |x| { yield x * 2; }
        };
        const total = fn(): u32 {
            const xs: [3]u32 = .{ 1, 2, 3 };
            let mut g = doubled(xs[..]);
            let mut sum: u32 = 0;
            while (g.next()) |v| { sum += v; }
            return sum;
        };
        const TOTAL: u32 = total();
        pub const main = fn(): i32 { return @intCast(i32, TOTAL); };
    )") == 12);
}

TEST_CASE("A generator left suspended at compile time ends with the analysis") {
    CHECK(helpers::compile_and_run(fmt::format(R"(
        {}
        const second = fn(): u32 {{
            let mut g = count_to(5);
            _ = g.next();
            return g.next().unwrap();
        }};
        const SECOND: u32 = second();
        pub const main = fn(): i32 {{ return @intCast(i32, SECOND); }};
    )",
                                               COUNT_TO)) == 1);
}

TEST_CASE("An `async fn` chain runs at compile time, suspending where a future is pending") {
    CHECK(helpers::compile_and_run(with_executor(R"(
        const double = async fn(x: i32): i32 {
            Once{}.await;
            return x * 2;
        };
        const chain = async fn(): i32 {
            let a = double(10).await;
            let b = double(a).await;
            return a + b;
        };
        const RESULT: i32 = run(chain());
        pub const main = fn(): i32 { return RESULT; };
    )")) == 60);
}

TEST_CASE("A generator made at compile time can't reach runtime code") {
    CHECK(helpers::raised(fmt::format(R"(
        {}
        const G = count_to(3);
        pub const main = fn(): i32 {{
            let mut g = G;
            return @intCast(i32, g.next().unwrap());
        }};
    )",
                                      COUNT_TO),
                          sema::error::COMPTIME_FRAME_ESCAPES));
}

TEST_CASE("An error in a compile-time frame's body is reported where the body fails") {
    CHECK(helpers::raised(R"(
        const bad = gen fn(): u32 {
            yield 1;
            @compileError("the generator body failed");
        };
        const run_bad = fn(): u32 {
            let mut g = bad();
            _ = g.next();
            return g.next().unwrap();
        };
        const F: u32 = run_bad();
        pub const main = fn(): i32 { return @intCast(i32, F); };
    )",
                          sema::error::COMPILE_ERROR_REACHED));
}

TEST_CASE("A generator is a `builtin.Iterator` at compile time too") {
    CHECK(helpers::compile_and_run(R"(
        const count_to = gen fn(n: i32): i32 {
            let mut i: i32 = 1;
            while (i <= n) {
                yield i;
                i += 1;
            }
        };
        const total = fn(it: &mut impl builtin.Iterator(Item = i32)): i32 {
            let mut sum: i32 = 0;
            while (it.next()) |v| { sum += v; }
            return sum;
        };
        const sum_to = fn(n: i32): i32 {
            let mut g = count_to(n);
            return total(&mut g);
        };
        const SUM: i32 = sum_to(6);
        pub const main = fn(): i32 { return SUM; };
    )") == 21);
}

TEST_CASE("A generator held in a struct is driven in place at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const ones = gen fn(n: i32): i32 {
            let mut i: i32 = 0;
            while (i < n) {
                yield 1;
                i += 1;
            }
        };
        const Holder = struct { g: @TypeOf(ones(0)), extra: i32 };
        const held = fn(): i32 {
            let mut h = Holder{ .g = ones(4), .extra = 40 };
            let mut sum: i32 = 0;
            while (h.g.next()) |v| { sum += v; }
            return sum + h.extra;
        };
        const HELD: i32 = held();
        pub const main = fn(): i32 { return HELD; };
    )") == 44);
}

TEST_CASE("A `gen fn` method and a pack generator run at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Range = struct {
            lo: i32,
            hi: i32,
            pub const each = gen fn(&self, step: i32): i32 {
                let mut i = self.lo;
                while (i < self.hi) {
                    yield i;
                    i += step;
                }
            };
        };
        const each_of = gen fn(xs: i32...): i32 {
            unroll for (xs) |x| { yield x; }
        };
        const both = fn(): i32 {
            let r = Range{ .lo = 1, .hi = 10 };
            let mut g = r.each(3);
            let mut sum: i32 = 0;
            while (g.next()) |v| { sum += v; }
            let mut p = each_of(4, 5, 6);
            let mut digits: i32 = 0;
            while (p.next()) |v| { digits = digits * 10 + v; }
            return sum * 1000 + digits;
        };
        const BOTH: i32 = both();
        pub const main = fn(): i32 { return @rem(BOTH, 256); };
    )") == (12 * 1'000 + 456) % 256);
}

TEST_CASE("A table a generator fills at compile time is a runtime constant") {
    CHECK(helpers::compile_and_run(R"(
        const squares = gen fn(n: usize): u32 {
            let mut i: u32 = 0;
            while (i < n) {
                yield i * i;
                i += 1;
            }
        };
        const table = fn(comptime n: usize): [n]u32 {
            let mut out: [n]u32 = @splat(0);
            let mut g = squares(n);
            let mut i: usize = 0;
            while (g.next()) |v| {
                out[i] = v;
                i += 1;
            }
            return out;
        };
        const SQUARES: [6]u32 = table(6);
        pub const main = fn(): i32 {
            let mut sum: u32 = 0;
            for (SQUARES) |s| { sum += s; }
            return @intCast(i32, sum);
        };
    )") == 55);
}

TEST_CASE("A by-value parameter takes a `&mut self` call at compile time, as a writable copy") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            n: i32,
            pub const bump = fn(&mut self): i32 {
                self.n += 1;
                return self.n;
            };
        };
        const bumped = fn(c: Counter): i32 {
            _ = c.bump();
            return c.bump();
        };
        const B: i32 = bumped(Counter{ .n = 40 });
        pub const main = fn(): i32 { return B; };
    )") == 42);
}

TEST_CASE("A `fn` field is called at compile time through memory or a pointer to it") {
    CHECK(helpers::compile_and_run(R"(
        const H = struct { step: fn(h: ^mut H, n: i32): i32, base: i32 };
        const add = fn(h: ^mut H, n: i32): i32 { return h.base + n; };
        const through = fn(): i32 {
            let mut h = H{ .step = add, .base = 40 };
            let p = ^mut h;
            return h.step(^mut h, 1) + p.step(p, 1) - 40;
        };
        const T: i32 = through();
        pub const main = fn(): i32 { return T; };
    )") == 42);
}

TEST_CASE("`@fieldParentPtr` of a compile-time field address names its struct") {
    CHECK(helpers::compile_and_run(R"(
        const Inner = struct { x: i32 };
        const Outer = struct { tag: i32, inner: Inner };
        const parent_tag = fn(): i32 {
            let mut o = Outer{ .tag = 42, .inner = .{ .x = 1 } };
            let p = ^mut o.inner;
            return @fieldParentPtr(Outer, "inner", p).tag;
        };
        const PARENT: i32 = parent_tag();
        pub const main = fn(): i32 { return PARENT; };
    )") == 42);
}

} // namespace ghoti::tests
