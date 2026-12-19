#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// An executor polling on the thread it runs on, a future pending once, and a stream's next item
constexpr std::string_view RUNTIME{R"(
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
    const Next = fn(comptime S: type): type { return struct { stream: &mut S }; };
    impl(S: type) builtin.Future for Next(S) {
        const Output = builtin.Option(i32);
        pub const poll = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(i32)) {
            return self.stream.poll_next(cx);
        };
        pub const poll_cancel = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(builtin.Option(i32))) {
            return if (self.stream.poll_cancel(cx).is_ready()) .ready(.none) else .pending;
        };
    }
    const squares = async gen fn(n: i32): i32 {
        let mut i: i32 = 1;
        while (i <= n) {
            Once{}.await;
            yield i * i;
            i += 1;
        }
    };
    const total = async fn(n: i32): i32 {
        let mut items = squares(n);
        let mut sum: i32 = 0;
        while (Next(@TypeOf(items)){ .stream = &mut items }.await) |v| { sum += v; }
        return sum;
    };
)"};

[[nodiscard]] auto with_runtime(std::string_view program) -> std::string {
    return fmt::format("{}\n{}", RUNTIME, program);
}

} // namespace

TEST_CASE("An `async gen fn` yields each item to `poll_next`, waiting where it awaits") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        pub const main = fn(): i32 { return run(total(4)); };
    )")) == 1 + 4 + 9 + 16);
}

TEST_CASE("An `async gen fn` runs at compile time, as a stream of compile-time items") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const AT_COMPTIME: i32 = run(total(5));
        pub const main = fn(): i32 { return AT_COMPTIME; };
    )")) == 55);
}

TEST_CASE("An `async gen fn` returns nothing, and only it and `gen fn` yield") {
    CHECK(helpers::raised(R"(
        const items = async gen fn(): i32 {
            yield 1;
            return 2;
        };
    )",
                          sema::error::RETURN_TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const output = async fn(): i32 {
            yield 1;
            return 2;
        };
        pub const main = fn(): i32 { _ = output(); return 0; };
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
}

TEST_CASE("An interface's `async gen fn` is met only by one of the same kind") {
    CHECK(helpers::raised(R"(
        const Source = interface { pub const items = async gen fn(&mut self): i32; };
        const Plain = struct { n: i32 };
        impl Source for Plain {
            pub const items = gen fn(&mut self): i32 { yield self.n; };
        }
        pub const main = fn(): i32 { let mut p = Plain{ .n = 1 }; _ = p.items(); return 0; };
    )",
                          sema::error::IMPL_SIGNATURE_MISMATCH));
}

} // namespace ghoti::tests
