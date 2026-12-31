#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// An executor polling on the thread it runs on, a future pending once, and a stream's next item
constexpr std::string_view RUNTIME{R"(
    const set_woken = fn(ctx: ^mut opaque, _: usize): void {
        let woken = @ptrCast(^mut bool, ctx);
        *woken = true;
    };
    const run = fn(future: auto): auto {
        let mut running = move future;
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
    const Next = fn(comptime S: type): type { return struct<'r> { stream: &'r mut S }; };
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
    // Counts the items it gave and the times its `defer` ran
    const Seen = struct { items: i32 = 0, cleanups: i32 = 0 };
    const watched = async gen fn(seen: &mut Seen, n: i32): i32 {
        defer seen.cleanups += 1;
        let mut i: i32 = 1;
        while (i <= n) {
            Once{}.await;
            seen.items += 1;
            yield i;
            i += 1;
        }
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

TEST_CASE("`for (s) |x| .await` takes each item of a stream it made, and ends it") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(seen: &mut Seen): i32 {
            let mut acc: i32 = 0;
            for (watched(seen, 4)) |v| .await { acc += v; }
            return acc;
        };
        pub const main = fn(): i32 {
            let mut seen: Seen = .{};
            return run(added(&mut seen)) + seen.items * 10 + seen.cleanups * 100;
        };
    )")) == 10 + 40 + 100);
}

TEST_CASE("`for (s) |x| .await` runs at compile time too") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(): i32 {
            let mut acc: i32 = 0;
            for (squares(4)) |v| .await { acc += v; }
            return acc;
        };
        const AT_COMPTIME: i32 = run(added());
        pub const main = fn(): i32 { return AT_COMPTIME; };
    )")) == 30);
}

TEST_CASE("Leaving `for (s) |x| .await` early cancels a stream it made, on every way out") {
    const auto [exit, expected]{GENERATE(table<std::string_view, i64>({
        {"if (v == 2) break;", 2 + 20 + 100},
        {"if (v == 2) return acc;", 1 + 20 + 100},
        {"if (v == 2) { acc += 10; continue; }", 19 + 40 + 100},
    }))};
    CAPTURE(exit);
    CHECK(helpers::compile_and_run(with_runtime(fmt::format(R"(
        const added = async fn(seen: &mut Seen): i32 {{
            let mut acc: i32 = 0;
            for (watched(seen, 4)) |v| .await {{
                {}
                acc += v;
            }}
            return acc + 1;
        }};
        pub const main = fn(): i32 {{
            let mut seen: Seen = .{{}};
            return run(added(&mut seen)) + seen.items * 10 + seen.cleanups * 100;
        }};
    )",
                                                            exit))) == expected);
}

TEST_CASE("`for (s) |x| .await` over a stream it didn't make leaves the rest to its owner") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(seen: &mut Seen): i32 {
            let mut items = watched(seen, 4);
            let mut acc: i32 = 0;
            for (items) |v| .await {
                if (v == 2) break;
                acc += v;
            }
            for (items) |v| .await { acc += 10 * v; }
            return acc;
        };
        pub const main = fn(): i32 {
            let mut seen: Seen = .{};
            return run(added(&mut seen)) + seen.items * 10 + seen.cleanups * 100;
        };
    )")) == 71 + 40 + 100);
}

TEST_CASE("`for (s) |x| .await` takes a borrowed `&mut` stream and leaves the rest to its owner") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const first_two = async fn(items: &mut auto): i32 {
            let mut acc: i32 = 0;
            for (items) |v| .await {
                acc += v;
                if (v == 2) break;
            }
            return acc;
        };
        const added = async fn(seen: &mut Seen): i32 {
            let mut items = watched(seen, 4);
            let head = first_two(&mut items).await;
            let mut tail: i32 = 0;
            for (items) |v| .await { tail += v; }
            return head + tail * 10;
        };
        pub const main = fn(): i32 {
            let mut seen: Seen = .{};
            return run(added(&mut seen)) + seen.cleanups * 100;
        };
    )")) == 3 + 70 + 100);
}

TEST_CASE("`for (s) |x| .await` takes a stream through a `dyn builtin.Stream`") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(): i32 {
            let mut items = squares(3);
            let erased: &mut dyn builtin.Stream(Item = i32) = &mut items;
            let mut acc: i32 = 0;
            for (erased) |v| .await { acc += v; }
            return acc;
        };
        const AT_COMPTIME: i32 = run(added());
        pub const main = fn(): i32 { return if (run(added()) == AT_COMPTIME) AT_COMPTIME else 0; };
    )")) == 14);
}

TEST_CASE("`for (...) |x| .await` walks streams, arrays and ranges in lockstep to the shortest") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(seen: &mut Seen): i32 {
            let weights = [_]i32{ 1, 2, 3, 4, 5 };
            let mut acc: i32 = 0;
            for (watched(seen, 3), squares(9), weights, 0..) |a, b, w, i| .await {
                acc += (a + b) * w + @intCast(i32, i);
            }
            return acc;
        };
        pub const main = fn(): i32 {
            let mut seen: Seen = .{};
            return run(added(&mut seen)) + seen.cleanups * 100;
        };
    )")) == ((1 + 1) * 1) + 0 + ((2 + 4) * 2) + 1 + ((3 + 9) * 3) + 2 + 100);
}

TEST_CASE("`for (...) |x| .await` asks no later iterable once an earlier one ends") {
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(seen: &mut Seen): i32 {
            let mut acc: i32 = 0;
            for (0..2, watched(seen, 5)) |i, v| .await { acc += @intCast(i32, i) * v; }
            return acc;
        };
        pub const main = fn(): i32 {
            let mut seen: Seen = .{};
            return run(added(&mut seen)) + seen.items * 10 + seen.cleanups * 100;
        };
    )")) == 2 + 20 + 100);
}

TEST_CASE("A `for (...) |x| .await` capture is a copy of its item") {
    CHECK(helpers::raised(with_runtime(R"(
        const added = async fn(): i32 {
            for (squares(2)) |&v| .await { _ = v; }
            return 0;
        };
        pub const main = fn(): i32 { return run(added()); };
    )"),
                          sema::error::ILLEGAL_UNWRAP_CAPTURE));
    CHECK(helpers::compile_and_run(with_runtime(R"(
        const added = async fn(): i32 {
            let mut acc: i32 = 0;
            for (squares(3), 1..) |mut v, i| .await {
                v += @intCast(i32, i);
                acc += v;
            }
            return acc;
        };
        pub const main = fn(): i32 { return run(added()); };
    )")) == 14 + 6);
}

namespace {

// A generator whose items are a `Result`, failing at the third through `?`
constexpr std::string_view FALLIBLE{R"(
    const Fail = enum { bad };
    const Res = builtin.Result(i32, Fail);
    const check = fn(x: i32): Res { return if (x == 3) .err(.bad) else .ok(x * 10); };
    const Log = struct { errs: i32 = 0, cleaned: i32 = 0 };
    const checked = KIND(log: &mut Log): Res {
        defer log.cleaned += 1;
        errdefer |e| { CAUGHT }
        let mut i: i32 = 1;
        while (i < 6) {
            AWAIT
            yield .ok(check(i)?);
            i += 1;
        }
    };
)"};

[[nodiscard]] auto fallible(bool is_async) -> std::string {
    auto       text{std::string{FALLIBLE}};
    const auto put{[&](std::string_view key, std::string_view value) {
        text.replace(text.find(key), key.size(), value);
    }};
    put("KIND", is_async ? "async gen fn" : "gen fn");
    put("CAUGHT", is_async ? "if (e) |_| { log.errs += 1; }" : "_ = e; log.errs += 1;");
    put("AWAIT", is_async ? "Once{}.await;" : "");
    return text;
}

} // namespace

TEST_CASE("`?` in a `gen fn` yields the residual last, then runs its errdefers and defers") {
    CHECK(helpers::compile_and_run(with_runtime(fmt::format(R"(
        {}
        const tally = fn(): i32 {{
            let mut log: Log = .{{}};
            let mut items = checked(&mut log);
            let mut acc: i32 = 0;
            while (items.next()) |r| {{
                match (r) {{
                    .ok(|v|) => acc += v,
                    .err => acc += 1,
                }}
            }}
            return acc + log.errs * 2 + log.cleaned * 4;
        }};
        const AT_COMPTIME: i32 = tally();
        pub const main = fn(): i32 {{ return if (tally() == AT_COMPTIME) AT_COMPTIME else 0; }};
    )",
                                                            fallible(false)))) ==
          10 + 20 + 1 + 2 + 4);
}

TEST_CASE("`?` in an `async gen fn` ends the stream the same way") {
    CHECK(helpers::compile_and_run(with_runtime(fmt::format(R"(
        {}
        const tally = async fn(): i32 {{
            let mut log: Log = .{{}};
            let mut acc: i32 = 0;
            for (checked(&mut log)) |r| .await {{
                match (r) {{
                    .ok(|v|) => acc += v,
                    .err => acc += 1,
                }}
            }}
            return acc + log.errs * 2 + log.cleaned * 4;
        }};
        const AT_COMPTIME: i32 = run(tally());
        pub const main = fn(): i32 {{
            return if (run(tally()) == AT_COMPTIME) AT_COMPTIME else 0;
        }};
    )",
                                                            fallible(true)))) ==
          10 + 20 + 1 + 2 + 4);
}

TEST_CASE("`?` in a generator needs a fallible item to rebuild the residual as") {
    CHECK(helpers::raised(R"(
        const check = fn(x: i32): builtin.Option(i32) { return if (x == 3) .none else .some(x); };
        const items = gen fn(): i32 {
            yield check(1)?;
        };
        pub const main = fn(): i32 { let mut g = items(); return g.next().unwrap(); };
    )",
                          sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
}

TEST_CASE("`for (...) |x| .await` reports what it can't walk where it's written") {
    const auto first_error{[](std::string_view source) {
        auto found{helpers::analysis_diagnostics(with_runtime(source))};
        REQUIRE_FALSE(found.errors.empty());
        return (*found.errors.begin()).snapshot();
    }};

    SECTION("an iterator, which a plain loop walks") {
        const auto error{first_error(R"(
            const counted = gen fn(): i32 { yield 1; };
            const added = async fn(): i32 {
                for (squares(2), counted()) |a, b| .await { _ = a + b; }
                return 0;
            };
            pub const main = fn(): i32 { return run(added()); };
        )")};
        CHECK(error.error_name == "TYPE_MISMATCH");
        CHECK(error.message.contains("not a 'Generator("));
    }

    SECTION("nothing to wait on") {
        const auto error{first_error(R"(
            const added = async fn(): i32 {
                let items = [_]i32{ 1, 2 };
                for (items, 0..) |a, i| .await { _ = a + @intCast(i32, i); }
                return 0;
            };
            pub const main = fn(): i32 { return run(added()); };
        )")};
        CHECK(error.message.contains("drop `.await` for a plain `for`"));
    }

    SECTION("a stream in a plain `for`") {
        const auto error{first_error(R"(
            const added = async fn(): i32 {
                for (squares(2)) |v| { _ = v; }
                return 0;
            };
            pub const main = fn(): i32 { return run(added()); };
        )")};
        CHECK(error.message.contains("with `.await` after the captures"));
        REQUIRE(error.fixes.size() == 1);
        CHECK(error.fixes.front().edits.front().replacement == ".await ");
    }
}

TEST_CASE("`for (s) |x| .await` belongs in an async body") {
    CHECK(helpers::raised(with_runtime(R"(
        pub const main = fn(): i32 {
            for (squares(2)) |v| .await { _ = v; }
            return 0;
        };
    )"),
                          sema::error::ILLEGAL_CONTROL_FLOW));
}

TEST_CASE("`for (...) |x| .await` views what is indexed once, through the interface") {
    constexpr std::string_view shelf{R"(
        let mut views: i32 = 0;
        const Shelf = struct {
            xs: [3]i32,
            pub const view = fn(&self, skipped: usize): i32 { return self.xs[skipped]; };
        };
        impl builtin.Indexable for Shelf {
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 { views += 1; return self.xs[..]; };
        }
        const shelf = fn(): Shelf { return .{ .xs = .{ 1, 2, 3 } }; };
    )"};
    const std::string_view     given{GENERATE("shelf()", "s", "&s")};
    CAPTURE(given);
    CHECK(helpers::compile_and_run(fmt::format(R"({}{}
        const go = async fn(): i32 {{
            let s = shelf();
            let mut acc: i32 = 0;
            for ({}, squares(9)) |x, y| .await {{ acc += x * y; }}
            return acc + s.xs[0];
        }};
        pub const main = fn(): i32 {{ return run(go()) * 2 + views; }};
    )",
                                               RUNTIME,
                                               shelf,
                                               given)) == (1 + 8 + 27 + 1) * 2 + 1);
}

TEST_CASE("A `for (...) |x| .await` over what is indexed is `Send` where that is") {
    const auto [extra, sends]{
        GENERATE(table<std::string_view, bool>({{"i32 = 0", true}, {"^i32 = nullptr", false}}))};
    CAPTURE(extra);
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const Row = struct {{ xs: [2]i32, extra: {} }};
        impl builtin.Indexable for Row {{
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 {{ return self.xs[..]; }};
        }}
        const go = async fn(): i32 {{
            let mut acc: i32 = 0;
            for (Row{{ .xs = .{{ 1, 2 }} }}, squares(2)) |x, y| .await {{ acc += x * y; }}
            return acc;
        }};
        pub const main = fn(): i32 {{
            const F = @TypeOf(go());
            return run(go()) + @intFromBool(i32, @implements(F, builtin.Send)) * 10;
        }};
    )",
                                               RUNTIME,
                                               extra)) == 9 + (sends ? 10 : 0));
}

TEST_CASE("`for (...) |x| .await` takes no items of an iterator that is indexed too") {
    CHECK(helpers::raised(fmt::format(R"({}
        const Both = struct {{ xs: [2]i32 }};
        impl builtin.Indexable for Both {{
            const Item = i32;
            pub const view = fn(&mut? self): []mut? i32 {{ return self.xs[..]; }};
        }}
        impl builtin.Iterator for Both {{
            const Item = i32;
            pub const next = fn(&mut self): builtin.Option(i32) {{ _ = self; return .none; }};
        }}
        const go = async fn(): void {{
            let mut b = Both{{ .xs = .{{ 1, 2 }} }};
            for (&mut b, squares(2)) |x, y| .await {{ _ = x + y; }}
        }};
        pub const main = fn(): i32 {{ run(go()); return 0; }};
    )",
                                      RUNTIME),
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("`for (...) |x| .await` copies no move-only item out of what keeps it") {
    const auto [given, fine]{GENERATE(table<std::string_view, bool>({
        {"move row", false},
        {"&row", false},
        {"&pair", false},
        {"pair[..]", false},
        {"move pair", true},
    }))};
    CAPTURE(given);
    const auto source{fmt::format(R"({}
        let mut dropped: i32 = 0;
        const Held = struct {{ v: i32 }};
        impl builtin.Drop for Held {{ pub const drop = fn(&mut self): void {{ dropped += self.v; }}; }}
        const Row = struct {{ xs: [2]Held }};
        impl builtin.Indexable for Row {{
            const Item = Held;
            pub const view = fn(&mut? self): []mut? Held {{ return self.xs[..]; }};
        }}
        const go = async fn(): void {{
            let row: Row = .{{ .xs = .{{ .{{ .v = 1 }}, .{{ .v = 2 }} }} }};
            let pair: [2]Held = .{{ .{{ .v = 10 }}, .{{ .v = 20 }} }};
            for ({}, squares(9)) |x, y| .await {{ walked += x.v; _ = y; }}
        }};
        let mut walked: i32 = 0;
        pub const main = fn(): i32 {{ run(go()); return dropped + walked; }};
    )",
                                  RUNTIME,
                                  given)};
    if (fine) {
        CHECK(helpers::compile_and_run(source) == 33 + 30);
    } else {
        CHECK(helpers::raised(source, sema::error::MOVE_ONLY_COPY));
    }
}

TEST_CASE("A list lent to a call that is over is walked like any other") {
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        const List = struct {{
            xs: [4]i32, n: usize,
            @[invalidates] const push = fn(&mut self, x: i32): void {{ self.xs[self.n] = x; self.n += 1; }};
            @[invalidates] const add = async fn(&mut self, x: i32): i32 {{ Once{{}}.await; self.push(x); return x; }};
            @[invalidates] const all = async fn(&mut self): i32 {{
                let mut sum = self.add(1).await + self.add(2).await;
                for (self.xs[0..self.n]) |x| {{ sum += x; }}
                return sum;
            }};
        }};
        const nums = gen fn(@[invalidates] l: &mut List): i32 {{ l.push(3); yield 5; l.push(4); yield 6; }};
        pub const main = fn(): i32 {{
            let mut l: List = .{{ .xs = .{{ 0, 0, 0, 0 }}, .n = 0 }};
            let mut sum = run(l.all());
            for (nums(&mut l)) |x| {{ sum += x; }}
            return sum * 10 + @intCast(i32, l.n);
        }};
    )",
                                               RUNTIME)) == 174);
}

} // namespace ghoti::tests
