#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("a `gen fn` yields each value to `next`, then gives `.none`") {
    CHECK(helpers::compile_and_run(R"(
        const evens = gen fn(below: u32): u32 {
            for (0..below) |i| {
                if (i % 2 == 0) yield i;
            }
        };

        pub const main = fn(): i32 {
            let mut g = evens(10);
            let mut sum: u32 = 0;
            while (g.next()) |v| { sum += v; }
            // Finished, it keeps giving `.none`
            if (g.next().is_some()) { return 1; }
            return @intCast(i32, sum);
        };
    )") == 20);
}

TEST_CASE("a generator keeps its locals and arguments across each `yield`") {
    CHECK(helpers::compile_and_run(R"(
        const fib = gen fn(count: i32, scale: i32): i32 {
            let mut a: i32 = 0;
            let mut b: i32 = 1;
            let mut n: i32 = 0;
            while (n < count) {
                yield a * scale;
                let next = a + b;
                a = b;
                b = next;
                n += 1;
            }
        };

        pub const main = fn(): i32 {
            let mut g = fib(7, 2);
            let mut last: i32 = 0;
            let mut seen: i32 = 0;
            while (g.next()) |v| {
                last = v;
                seen += 1;
            }
            return last + seen; // 8 * 2 + 7
        };
    )") == 23);
}

TEST_CASE("`deinit` at a `yield` runs the pending defers once, as finishing does") {
    CHECK(helpers::compile_and_run(R"(
        const counted = gen fn(log: ^mut i32): i32 {
            defer *log += 100;
            yield 1;
            {
                defer *log += 10;
                yield 2;
            }
            yield 3;
        };

        pub const main = fn(): i32 {
            let mut dropped: i32 = 0;
            let mut a = counted(^mut dropped);
            _ = a.next();
            _ = a.next();
            a.deinit();
            a.deinit();

            let mut finished: i32 = 0;
            let mut b = counted(^mut finished);
            while (b.next()) |_| {}
            b.deinit();

            let mut unstarted: i32 = 0;
            let mut c = counted(^mut unstarted);
            c.deinit();
            if (c.next().is_some()) { return 1; }
            return dropped + finished + unstarted; // 110 + 110 + 0
        };
    )") == 220);
}

TEST_CASE("a generator is a `builtin.Iterator` of what it yields") {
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

        pub const main = fn(): i32 {
            let mut g = count_to(6);
            return total(&mut g);
        };
    )") == 21);
}

TEST_CASE("a generator held in a struct is driven in place") {
    CHECK(helpers::compile_and_run(R"(
        const ones = gen fn(n: i32): i32 {
            let mut i: i32 = 0;
            while (i < n) {
                yield 1;
                i += 1;
            }
        };
        const Holder = struct { g: @TypeOf(ones(0)), extra: i32 };

        pub const main = fn(): i32 {
            let mut h = Holder{ .g = ones(4), .extra = 40 };
            let mut sum: i32 = 0;
            while (h.g.next()) |v| { sum += v; }
            return sum + h.extra;
        };
    )") == 44);
}

TEST_CASE("a generator moved after it started panics in a safe build", "[.panic]") {
    // Copying `a`'s bytes over `b` moves a started generator; `b` alone runs fine
    constexpr std::string_view program{R"(
        const ones = gen fn(): i32 {
            yield 1;
            yield 1;
        };

        pub const main = fn(): i32 {
            const Pair = struct { a: @TypeOf(ones()), b: @TypeOf(ones()) };
            let mut p = Pair{ .a = ones(), .b = ones() };
            _ = p.a.next();
            let size = @sizeOf(@TypeOf(ones()));
            {}
            _ = p.b.next();
            return 7;
        };
    )"};
    CHECK(helpers::compile_and_run(program) == 7);

    std::string moved{program};
    moved.replace(moved.find("{}"),
                  2,
                  "@memcpy(@sliceFromPtr(@ptrCast(^mut u8, ^mut p.b), size), "
                  "@sliceFromPtr(@ptrCast(^u8, ^p.a), size));");
    CHECK(helpers::compile_and_run(moved) != 7);
}

TEST_CASE("a generator can't be copied out of where it is") {
    CHECK(helpers::raised(R"(
        const ones = gen fn(): i32 { yield 1; };
        pub const main = fn(): i32 {
            let mut a = ones();
            let mut b = a;
            _ = b.next();
            return 0;
        };
    )",
                          sema::error::PINNED_COPY));
    CHECK(helpers::raised(R"(
        const ones = gen fn(): i32 { yield 1; };
        const take = fn(g: @TypeOf(ones())): void { _ = g; };
        pub const main = fn(): void {
            let mut a = ones();
            take(a);
        };
    )",
                          sema::error::PINNED_COPY));
}

TEST_CASE("what a `gen fn` may not do is reported where it's written") {
    CHECK(helpers::raised("const f = fn(): void { yield 1; };", sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised("const g = gen fn(): i32 { return 1; };",
                          sema::error::RETURN_TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const parse = fn(): builtin.Option(i32) { return .{ .some = 1 }; };
        const g = gen fn(): i32 { yield parse()?; };
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised("const g = gen fn(): i32 { errdefer {} yield 1; };",
                          sema::error::ERRDEFER_IN_INFALLIBLE_FN));
    CHECK(helpers::raised("const g = gen fn(): i32 { defer { yield 2; } yield 1; };",
                          sema::error::DEFER_BODY_JUMP));
    CHECK(helpers::raised(R"(
        const g = gen fn(): void { };
        pub const main = fn(): void { _ = g(); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const g = gen fn(comptime T: type, x: T): T { yield x; };
        pub const main = fn(): void { _ = g(i32, 1); };
    )",
                          sema::error::NOT_IMPLEMENTED));
}

} // namespace ghoti::tests
