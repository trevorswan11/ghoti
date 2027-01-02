#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// An executor polling on this thread, and a future pending `left` times before it's ready
constexpr std::string_view RUNTIME{R"(
    const set_woken = fn(ctx: ^mut opaque, _: usize): void {
        let woken = @ptrCast(^mut bool, ctx);
        *woken = true;
    };

    let mut polls: i32 = 0;

    const run = fn(future: auto): auto {
        let mut running = move future;
        let mut woken = false;
        let mut cx: builtin.Context = .{
            .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut woken), .wake_fn = set_woken },
        };
        loop {
            woken = false;
            polls += 1;
            match (running.poll(&mut cx)) {
                .ready(|out|) => return out,
                .pending => {},
            }
            if (!woken) { @panic("a pending future never woke its waker"); }
        }
    };

    const Pending = struct {
        left: i32,
        value: i32,

        pub const poll = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(i32) {
            if (self.left == 0) { return .{ .ready = self.value }; }
            self.left -= 1;
            cx.waker.wake();
            return .{ .pending = {} };
        };

        // Stops at once, unless it was about to be ready and hands its value back anyway
        pub const poll_cancel = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(i32)) {
            _ = cx;
            if (self.left == 0) { return .{ .ready = .{ .some = self.value } }; }
            return .{ .ready = .{ .none = {} } };
        };
    };
    impl builtin.Future for Pending { const Output = i32; }

    // Polls `before` times, then cancels until the future answers
    const cancel_after = fn(future: auto, before: i32): auto {
        let mut running = move future;
        let mut woken = false;
        let mut cx: builtin.Context = .{
            .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut woken), .wake_fn = set_woken },
        };
        let mut left = before;
        while (left > 0) {
            _ = running.poll(&mut cx);
            left -= 1;
        }
        loop {
            match (running.poll_cancel(&mut cx)) {
                .ready(|out|) => {
                    builtin.retire(move running);
                    return out;
                },
                .pending => {},
            }
        }
    };
)"};

[[nodiscard]] auto with_runtime(std::string_view program) -> std::string {
    return fmt::format("{}\n{}", RUNTIME, program);
}

} // namespace

TEST_CASE("an `async fn` with nothing to wait for is ready at its first poll") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const answer = async fn(): i32 { return 42; };

        pub const main = fn(): i32 {
            let out = run(answer());
            return out + polls; // 42 after 1 poll
        };
    )")) == 43);
}

TEST_CASE("a slice argument reaches the frame whole, and slices from it there") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const count = async fn(tag: u8, buf: []u8): usize {
            _ = Pending{ .left = 1, .value = 0 }.await;
            return buf.len + tag;
        };
        const End = struct {
            pub const measure = async fn(&mut self, buf: []u8): usize {
                _ = self;
                return count(0, buf[1..]).await;
            };
        };
        const both = async fn(): usize {
            let mut end: End = .{};
            let s: []u8 = "piped";
            return (try_end(&mut end, s)) * 10 + count(1, "ab").await;
        };
        const try_end = fn(end: &mut End, s: []u8): usize {
            return run(end.measure(s));
        };

        pub const main = fn(): i32 {
            return @intCast(i32, run(both()));
        };
    )")) == 40 + 3);
}

TEST_CASE("`.await` suspends while a future is pending, keeping the body's locals") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const sum = async fn(start: i32): i32 {
            let mut total = start;
            total += Pending{ .left = 2, .value = 10 }.await;
            let mut held = Pending{ .left = 1, .value = 5 };
            total += held.await;
            return total;
        };

        pub const main = fn(): i32 {
            let out = run(sum(100));
            return out - 100 + polls; // 15, after 2 + 1 pending polls and the last
        };
    )")) == 19);
}

TEST_CASE("an `@[align(n)]` local kept across an `.await` stays aligned in the frame") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const aligned = async fn(): usize {
            @[align(32)] let mut x: u64 = 7;
            x += @intCast(u64, Pending{ .left = 1, .value = 2 }.await);
            return @intFromPtr(^x) % 32 * 100 + @intCast(usize, x);
        };

        pub const main = fn(): i32 {
            return @intCast(i32, run(aligned()));
        };
    )")) == 9);
}

TEST_CASE("a chain of futures built in each other's frames gives each output") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const leaf = async fn(x: i32): i32 {
            let mut buf: [256]i32 = @splat(x);
            buf[5] += Pending{ .left = 1, .value = 1 }.await;
            return buf[5];
        };
        const mid = async fn(x: i32): i32 { return leaf(x).await + leaf(x + 1).await; };
        const top = async fn(x: i32): i32 { return mid(x).await * 2; };

        pub const main = fn(): i32 {
            return run(top(3)); // ((3 + 1) + (4 + 1)) * 2
        };
    )")) == 18);
}

TEST_CASE("an `async fn` awaits the futures other `async fn` calls make") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const twice = async fn(x: i32): i32 {
            return Pending{ .left = 1, .value = x }.await * 2;
        };
        const both = async fn(): i32 {
            return twice(3).await + twice(4).await;
        };

        pub const main = fn(): i32 {
            return run(both()) + polls; // 14 after 3 polls
        };
    )")) == 17);
}

TEST_CASE("an `async fn` returning nothing, with defers and `?`, runs like a plain one") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const checked = fn(x: i32): builtin.Result(i32, u8) {
            if (x < 0) { return .{ .err = 1 }; }
            return .{ .ok = x };
        };
        const step = async fn(log: ^mut i32, x: i32): builtin.Result(i32, u8) {
            defer *log += 100;
            let got = Pending{ .left = 1, .value = x }.await;
            let ok = checked(got)?;
            return .{ .ok = ok + 1 };
        };
        const record = async fn(log: ^mut i32): void {
            *log += 1;
            _ = Pending{ .left = 1, .value = 0 }.await;
            *log += 1;
        };

        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            let good = run(step(^mut log, 4));
            let bad = run(step(^mut log, -1));
            run(record(^mut log));
            let mut score: i32 = log; // 100 + 100 + 2
            match (good) { .ok(|v|) => { score += v; }, .err => {} }
            match (bad) { .ok => {}, .err(|e|) => { score += @as(i32, e) * 1000; } }
            return score - 1000; // 202 + 5
        };
    )")) == 207);
}

TEST_CASE("where `.await` and `async fn` can't be used is reported") {
    CHECK(helpers::raised(R"(
        const f = fn(x: i32): i32 { return x.await; };
        pub const main = fn(): i32 { return f(1); };
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised(R"(
        const g = gen fn(x: i32): i32 { yield x.await; };
        pub const main = fn(): void { _ = g(1); };
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised(R"(
        const f = async fn(x: i32): i32 { return x.await; };
        pub const main = fn(): void { _ = f(1); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const f = async fn(n: i32): i32 {
            if (n == 0) { return 0; }
            return f(n - 1).await + 1;
        };
        pub const main = fn(): void { _ = f(3); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const f = async fn(): auto { return 1; };
        pub const main = fn(): void { _ = f(); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("cancelling at an `.await` runs its defers and errdefers, and gives `.none`") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const job = async fn(log: ^mut i32, wait: i32): builtin.Result(i32, u8) {
            defer *log += 1;
            errdefer |e| {
                match (e) {
                    .none => { *log += 10; },
                    .some => { *log += 100; },
                }
            }
            let v = Pending{ .left = wait, .value = 5 }.await;
            if (v < 0) { return .{ .err = 1 }; }
            return .{ .ok = v };
        };

        pub const main = fn(): i32 {
            // Cancelled while it waits: errdefer sees `.none`, then defer
            let mut stopped: i32 = 0;
            let none = cancel_after(job(^mut stopped, 3), 1);
            if (none.is_some()) { return 1; }

            // Cancelled before it starts: nothing runs
            let mut untouched: i32 = 0;
            let never = cancel_after(job(^mut untouched, 3), 0);
            if (never.is_some()) { return 2; }

            // Cancelled when the future it waits for finished anyway: it returns normally
            let mut finished: i32 = 0;
            let anyway = cancel_after(job(^mut finished, 1), 1);
            let mut got: i32 = 0;
            match (anyway) {
                .some(|r|) => match (r) { .ok(|v|) => { got = v; }, .err => {} },
                .none => { return 3; },
            }
            if (stopped != 11) { return 4; }
            if (untouched != 0) { return 5; }
            if (finished != 1 or got != 5) { return 6; }
            return 42;
        };
    )")) == 42);
}

TEST_CASE("cancelling releases a value once, whether or not the body has handed it on") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        @[move_only] const Owner = struct {
            log: ^mut i32,
            pub const release = fn(self): void { *self.log += 1; };
            pub const keep = fn(self): void { *self.log += 10; };
        };

        const job = async fn(log: ^mut i32): builtin.Option(i32) {
            let owner: Owner = .{ .log = log };
            errdefer owner.release();
            _ = Pending{ .left = 2, .value = 0 }.await;
            owner.keep();
            return .{ .some = Pending{ .left = 2, .value = 0 }.await };
        };

        pub const main = fn(): i32 {
            let mut before: i32 = 0;
            _ = cancel_after(job(^mut before), 1);
            let mut after: i32 = 0;
            _ = cancel_after(job(^mut after), 4);
            let mut whole: i32 = 0;
            _ = run(job(^mut whole));
            return before * 100 + after + whole;
        };
    )")) == 120);
}

TEST_CASE("a cancelled body goes on to its next `.await`, where cancelling applies again") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const two = async fn(log: ^mut i32): i32 {
            defer *log += 1;
            let a = Pending{ .left = 1, .value = 20 }.await;
            *log += a;
            let b = Pending{ .left = 1, .value = 300 }.await;
            *log += b;
            return a + b;
        };

        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            let out = cancel_after(two(^mut log), 1);
            if (out.is_some()) { return 1; }
            return log; // the first finished anyway, the second stopped: 20 + 1
        };
    )")) == 21);
}

TEST_CASE("an `.await` inside a `defer` runs to the end, even while cancelling") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const tidy = async fn(log: ^mut i32): i32 {
            defer {
                let closed = Pending{ .left = 2, .value = 7 }.await;
                *log += closed;
            }
            let v = Pending{ .left = 3, .value = 1 }.await;
            return v;
        };

        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            let out = cancel_after(tidy(^mut log), 1);
            if (out.is_some()) { return 1; }
            return log;
        };
    )")) == 7);
}

TEST_CASE("an async closure keeps what it captures for its future") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        pub const main = fn(): i32 {
            let base: i32 = 5;
            let add = async fn(x: i32): i32 |base| {
                return Pending{ .left = 1, .value = x }.await + base;
            };
            return run(add(3));
        };
    )")) == 8);
}

TEST_CASE("a future is awaited through a reference, a `dyn` one included") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const twice = async fn(x: i32): i32 {
            return Pending{ .left = 1, .value = x }.await * 2;
        };
        const erased = async fn(f: &mut dyn builtin.Future(Output = i32)): i32 {
            return f.await + 1;
        };
        const direct = async fn(f: &mut @TypeOf(twice(0))): i32 {
            return f.await + 2;
        };

        pub const main = fn(): i32 {
            let mut a = twice(10);
            let mut b = twice(5);
            return run(erased(&mut a)) + run(direct(&mut b)); // 21 + 12
        };
    )")) == 33);
}

TEST_CASE("an interface's async method dispatches statically to each impl's") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const Source = interface {
            pub const read = async fn(&mut self): i32;
        };
        const Counter = struct { n: i32 };
        impl Source for Counter {
            pub const read = async fn(&mut self): i32 {
                self.n += 1;
                return Pending{ .left = 1, .value = self.n }.await;
            };
        }
        const total = async fn(s: &mut impl Source): i32 {
            return s.read().await + s.read().await;
        };

        pub const main = fn(): i32 {
            let mut c = Counter{ .n = 0 };
            return run(total(&mut c));
        };
    )")) == 3);

    CHECK(helpers::raised(R"(
        const Source = interface { pub const read = async fn(&mut self): i32; };
        const Plain = struct { n: i32 };
        impl Source for Plain { pub const read = fn(&mut self): i32 { return self.n; }; }
        pub const main = fn(): void { let mut p = Plain{ .n = 1 }; _ = p.read(); };
    )",
                          sema::error::IMPL_SIGNATURE_MISMATCH));
    CHECK(helpers::raised(R"(
        const Source = interface { pub const read = async fn(&mut self): i32; };
        const use = fn(s: &mut dyn Source): void { _ = s; };
    )",
                          sema::error::DYN_BY_VALUE_SELF));
}

TEST_CASE("a `@[pinned]` struct is never copied out of a place") {
    CHECK(helpers::raised(R"(
        @[pinned] const Node = struct { v: i32 };
        pub const main = fn(): i32 {
            let mut a = Node{ .v = 1 };
            let b = a;
            return b.v;
        };
    )",
                          sema::error::PINNED_COPY));
    CHECK(helpers::compile_and_run(R"(
        @[pinned] const Node = struct { v: i32 };
        const make = fn(v: i32): Node { return .{ .v = v }; };
        pub const main = fn(): i32 {
            let mut a = make(4);
            a.v += 1;
            return a.v;
        };
    )") == 5);
    CHECK(helpers::raised("@[pinned] const N = 3;", sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("`take` moves a future that was never polled, leaving one that's finished") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const twice = async fn(x: i32): i32 {
            return Pending{ .left = 1, .value = x }.await * 2;
        };

        pub const main = fn(): i32 {
            let mut f = twice(7);
            return run(f.take());
        };
    )")) == 14);
}

TEST_CASE("futures awaited one at a time share their frame's space") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const wide = async fn(x: i64): i64 {
            let big: [8]i64 = .{ x, x, x, x, x, x, x, x };
            _ = Pending{ .left = 1, .value = 0 }.await;
            return big[0] + big[7];
        };
        const one_then_other = async fn(c: bool): i64 {
            if (c) return wide(1).await;
            return wide(2).await + wide(3).await;
        };
        const both_at_once = async fn(): i64 {
            let mut a = wide(1);
            let mut b = wide(2);
            return a.await + b.await;
        };

        pub const main = fn(): i32 {
            const one = @sizeOf(@TypeOf(wide(0)));
            if (@sizeOf(@TypeOf(one_then_other(true))) >= 2 * one) return 1;
            if (@sizeOf(@TypeOf(both_at_once())) < 2 * one) return 2;
            if (run(one_then_other(true)) != 2) return 3;
            if (run(one_then_other(false)) != 10) return 4;
            if (run(both_at_once()) != 6) return 5;
            return 0;
        };
    )")) == 0);
}

TEST_CASE("an async fn that awaits itself is an error, since its frame would hold itself") {
    CHECK(helpers::raised(R"(
        const count = async fn(n: i32): i32 {
            if (n == 0) return 0;
            return count(n - 1).await + 1;
        };
        pub const main = fn(): void { _ = count(3); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("an async fn may await itself through memory its frame's size is asked for") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        @[align(16)] let mut heap: [4096]u8 = undefined;
        let mut used: usize = 0;
        const place = fn(value: auto): ^mut @TypeOf(value) {
            const T = @TypeOf(value);
            let at = @ptrCast(^mut T, @alignCast(^align(16) mut u8, ^mut heap[used]));
            used += (@sizeOf(T) + 15) / 16 * 16;
            *at = move value;
            return at;
        };
        const depth = async fn(n: i32): i32 {
            if (n == 0) return 0;
            let inner: &mut dyn builtin.Future(Output = i32) = @refFromPtr(place(depth(n - 1)));
            return inner.await + 1;
        };
        pub const main = fn(): i32 { return run(depth(5)); };
    )")) == 5);
}

TEST_CASE("`@TypeOf` asks an async body's operand for its type alone") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const twice = async fn(x: i32): i32 { return x * 2; };
        const part = fn(x: i32): builtin.Option(i32) { return if (x > 0) .some(x) else .none; };
        const go = async fn(): builtin.Option(i32) {
            const Awaited = @TypeOf(twice(1).await);
            const Unwrapped = @TypeOf(part(1)?);
            let y: Awaited = part(4)?;
            return .some(y + twice(3).await + @as(i32, @sizeOf(Unwrapped)));
        };
        pub const main = fn(): i32 { return run(go()).unwrap_or(1); };
    )")) == 14);
}

TEST_CASE("An error beside `@TypeOf` of a call leaves an async body nothing of it to drop") {
    CHECK(helpers::raised(with_runtime(R"(
        const twice = async fn(x: i32): i32 { return x * 2; };
        const go = async fn(): i32 { return missing(@TypeOf(twice(1))); };
        pub const main = fn(): i32 { return run(go()); };
    )"),
                          sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("An `errdefer |e|` no failure reaches needs nothing else to name its `Option`") {
    CHECK(helpers::compile_and_run(R"(
        const job = async fn(x: i32): builtin.Result(i32, u8) {
            errdefer |e| { _ = e; }
            return .ok(x);
        };
        pub const main = fn(): i32 { _ = job(1); return 6; };
    )") == 6);
}

} // namespace ghoti::tests
