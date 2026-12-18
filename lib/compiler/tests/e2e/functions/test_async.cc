#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// An executor polling on this thread, and a future pending `left` times before it's ready
constexpr std::string_view RUNTIME{R"(
    const set_woken = fn(ctx: ^mut opaque) callconv(.c): void {
        let woken = @ptrCast(^mut bool, ctx);
        *woken = true;
    };

    let mut polls: i32 = 0;

    const run = fn(future: auto): auto {
        let mut running = future;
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
    };
    impl builtin.Future for Pending { const Output = i32; }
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

} // namespace ghoti::tests
