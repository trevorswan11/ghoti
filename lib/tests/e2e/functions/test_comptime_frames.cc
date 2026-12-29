#include <algorithm>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// An executor polling on the thread it runs on, and a future pending once before it's ready
constexpr std::string_view EXECUTOR{R"(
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

TEST_CASE("Dropping a generator at compile time runs the defers pending at the `yield`") {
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
            builtin.drop(move g);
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
    )") == ((12 * 1'000) + 456) % 256);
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

TEST_CASE("`^mut self` in a `&mut self` method is the address the reference holds") {
    CHECK(helpers::compile_and_run(with_executor(R"(
        const S = struct {
            n: i32,
            pub const bump = fn(&mut self): i32 {
                let p = ^mut self;
                p.n += 1;
                return self.n;
            };
        };
        const plain = fn(): i32 {
            let mut s: S = .{ .n = 1 };
            return s.bump();
        };
        const in_frame = async fn(): i32 {
            let mut s: S = .{ .n = 5 };
            Once{}.await;
            return s.bump();
        };
        const A: i32 = plain();
        const B: i32 = run(in_frame());
        pub const main = fn(): i32 {
            let same = A == plain() and B == run(in_frame());
            return if (same) A + B * 10 else 0;
        };
    )")) == 62);
}

TEST_CASE("`.await` through a `&mut dyn Future` runs at compile time") {
    CHECK(helpers::compile_and_run(with_executor(R"(
        const leaf = async fn(x: i32): i32 {
            Once{}.await;
            return x * 2;
        };
        const outer = async fn(): i32 {
            let mut inner = leaf(20);
            let erased: &mut dyn builtin.Future(Output = i32) = &mut inner;
            return 2 + erased.await;
        };
        const AT_COMPILE_TIME: i32 = run(outer());
        pub const main = fn(): i32 {
            return if (run(outer()) == AT_COMPILE_TIME) AT_COMPILE_TIME else 0;
        };
    )")) == 42);
}

TEST_CASE("Only live frames count toward `@setEvalFrameLimit`") {
    constexpr std::string_view TWO{R"(
        const two = gen fn(x: u32): u32 { yield x; yield x + 1; };
    )"};

    SECTION("finished frames stop counting") {
        CHECK(helpers::compile_and_run(fmt::format(R"(
            {}
            const many = fn(): u32 {{
                @setEvalFrameLimit(2);
                let mut total: u32 = 0;
                for (0..20) |i| {{
                    let mut g = two(@intCast(u32, i));
                    while (g.next()) |v| {{ total += v; }}
                }}
                return total;
            }};
            const T: u32 = many();
            pub const main = fn(): i32 {{ return @intCast(i32, T / 10); }};
        )",
                                                   TWO)) == 40);
    }

    SECTION("live frames past the limit are an error that names it") {
        auto       found{helpers::analysis_diagnostics(fmt::format(R"(
            {}
            const held = fn(): u32 {{
                @setEvalFrameLimit(2);
                let mut a = two(1);
                let mut b = two(10);
                let mut c = two(100);
                return a.next().unwrap() + b.next().unwrap() + c.next().unwrap();
            }};
            pub const T: u32 = held();
        )",
                                                                   TWO))};
        const auto at{std::ranges::find_if(found.errors, [](const sema::diagnostic& d) {
            return d.get_error() == sema::error::COMPTIME_EVALUATION_FAILED;
        })};
        REQUIRE(at != found.errors.end());
        CHECK(at->snapshot().message.contains("@setEvalFrameLimit"));
    }

    SECTION("raising it lets them all live") {
        CHECK(helpers::compile_and_run(fmt::format(R"(
            {}
            const held = fn(): u32 {{
                @setEvalFrameLimit(3);
                let mut a = two(1);
                let mut b = two(10);
                let mut c = two(100);
                return a.next().unwrap() + b.next().unwrap() + c.next().unwrap();
            }};
            const T: u32 = held();
            pub const main = fn(): i32 {{ return @intCast(i32, T); }};
        )",
                                                   TWO)) == 111);
    }
}

TEST_CASE("A limit a frame's body sets holds across its suspensions only") {
    CHECK(helpers::compile_and_run(R"(
        const spin = gen fn(): u32 {
            @setEvalUnrollLimit(1000);
            let mut i: u32 = 0;
            while (i < 600) { i += 1; }
            yield i;
            while (i < 1200) { i += 1; }
            yield i;
        };
        const both = fn(): u32 {
            let mut g = spin();
            let first = g.next().unwrap();
            let second = g.next().unwrap();
            return (second - first) / 10;
        };
        const T: u32 = both();
        pub const main = fn(): i32 { return @intCast(i32, T); };
    )") == 60);
}

namespace {

// A random program whose generator runs at compile time and at runtime, returning 0 when they agree
class parity_program {
  public:
    explicit parity_program(u64 seed) : rng_{seed}, is_async_{seed % 2 == 1} {}

    [[nodiscard]] auto source() -> std::string {
        const std::vector<std::string> visible{"seed"};
        auto                           body{block(visible, 0)};
        const auto                     keyword{is_async_ ? "async gen fn" : "gen fn"};
        const auto                     argument{rng_() % 1'000};
        if (!is_async_) {
            return fmt::format(R"(
                const make = {}(seed: u32): u32 {{
                    {}
                }};
                const fold = fn(seed: u32): u32 {{
                    let mut items = make(seed);
                    let mut hash: u32 = 7;
                    while (items.next()) |v| {{ hash = hash *% 31 +% v; }}
                    return hash;
                }};
                const AT_COMPILE_TIME: u32 = fold({});
                pub const main = fn(): i32 {{ return if (fold({}) == AT_COMPILE_TIME) 0 else 1; }};
            )",
                               keyword,
                               body,
                               argument,
                               argument);
        }
        return with_executor(fmt::format(R"(
            const Next = fn(comptime S: type): type {{ return struct<'r> {{ stream: &'r mut S }}; }};
            impl(S: type) builtin.Future for Next(S) {{
                const Output = builtin.Option(u32);
                pub const poll = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(u32)) {{
                    return self.stream.poll_next(cx);
                }};
                pub const poll_cancel = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(builtin.Option(u32))) {{
                    return if (self.stream.poll_cancel(cx).is_ready()) .ready(.none) else .pending;
                }};
            }}
            const make = {}(seed: u32): u32 {{
                {}
            }};
            const fold_async = async fn(seed: u32): u32 {{
                let mut items = make(seed);
                let mut hash: u32 = 7;
                while (Next(@TypeOf(items)){{ .stream = &mut items }}.await) |v| {{ hash = hash *% 31 +% v; }}
                return hash;
            }};
            const fold = fn(seed: u32): u32 {{ return run(fold_async(seed)); }};
            const AT_COMPILE_TIME: u32 = fold({});
            pub const main = fn(): i32 {{ return if (fold({}) == AT_COMPILE_TIME) 0 else 1; }};
        )",
                                         keyword,
                                         body,
                                         argument,
                                         argument));
    }

  private:
    std::mt19937_64 rng_;
    bool            is_async_;
    usize           names_{0};

    [[nodiscard]] auto pick(usize n) -> usize { return static_cast<usize>(rng_() % n); }

    [[nodiscard]] auto expr(const std::vector<std::string>& visible, usize depth) -> std::string {
        switch (depth > 2 ? pick(2) : pick(5)) {
        case 0: return visible[pick(visible.size())];
        case 1: return fmt::format("{}", rng_() % 100);
        case 2:
            return fmt::format("({} +% {})", expr(visible, depth + 1), expr(visible, depth + 1));
        case 3:
            return fmt::format("({} *% {})", expr(visible, depth + 1), expr(visible, depth + 1));
        default:
            return fmt::format("({} ^ {})", expr(visible, depth + 1), expr(visible, depth + 1));
        }
    }

    [[nodiscard]] auto block(std::vector<std::string> visible, usize depth) -> std::string {
        std::string              out;
        std::vector<std::string> declared;
        const auto               statements{1 + pick(4)};
        for (usize i{0}; i < statements; ++i) {
            switch (depth > 1 ? pick(3) : pick(6)) {
            case 0: {
                auto name{fmt::format("val{}", names_++)};
                out +=
                    fmt::format("let mut {}: u32 = 0; {} +%= {};\n", name, name, expr(visible, 0));
                visible.emplace_back(name);
                declared.emplace_back(std::move(name));
                break;
            }
            case 1: out += fmt::format("yield {};\n", expr(visible, 0)); break;
            case 2:
                if (is_async_) {
                    out += "Once{}.await;\n";
                } else {
                    out += fmt::format("yield {};\n", expr(visible, 0));
                }
                break;
            case 3: {
                auto index{fmt::format("idx{}", names_++)};
                auto inner{visible};
                inner.emplace_back(fmt::format("@intCast(u32, {})", index));
                out += fmt::format(
                    "for (0..{}) |{}| {{\n{}}}\n", pick(4), index, block(inner, depth + 1));
                break;
            }
            default:
                out += fmt::format("if ({} % 2 == 0) {{\n{}}} else {{\n{}}}\n",
                                   expr(visible, 0),
                                   block(visible, depth + 1),
                                   block(visible, depth + 1));
                break;
            }
        }
        for (const auto& name : declared) { out += fmt::format("yield {};\n", name); }
        return out;
    }
};

auto check_parity(u64 seed) -> void {
    parity_program program{seed};
    const auto     source{program.source()};
    INFO(source);
    CHECK(helpers::compile_and_run(source) == 0);
}

} // namespace

TEST_CASE("A random generator gives the same items at compile time as at runtime") {
    check_parity(GENERATE(range(0UZ, 6UZ)));
}

TEST_CASE("Generator parity fuzz", "[.fuzz-parity]") { check_parity(GENERATE(range(6UZ, 206UZ))); }

} // namespace ghoti::tests
