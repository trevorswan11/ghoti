#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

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

TEST_CASE("an `@[align(n)]` local kept across a `yield` stays aligned in the frame") {
    CHECK(helpers::compile_and_run(R"(
        const aligned = gen fn(): usize {
            let small: u8 = 1;
            @[align(64)] let mut x: u32 = 5;
            yield @intFromPtr(^x) % 64;
            x += small;
            yield x;
        };

        pub const main = fn(): i32 {
            let mut g = aligned();
            let misaligned = g.next().unwrap();
            let value = g.next().unwrap();
            if (@alignOf(@TypeOf(g)) < 64) { return 1; }
            return @intCast(i32, misaligned * 100 + value);
        };
    )") == 6);
}

TEST_CASE("Dropping a generator at a `yield` runs the pending defers once, as finishing does") {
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
            _ = a;
            let mut finished: i32 = 0;
            let mut b = counted(^mut finished);
            while (b.next()) |_| {}
            _ = b;

            let mut unstarted: i32 = 0;
            let mut c = counted(^mut unstarted);
            builtin.drop(move c);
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

TEST_CASE("`@TypeOf` and `@sizeOf` of a generator in place copy nothing") {
    CHECK(helpers::compile_and_run(R"(
        const ones = gen fn(): i32 { yield 1; };
        pub const main = fn(): i32 {
            let mut a = ones();
            const T = @TypeOf(a);
            if (@sizeOf(T) != @sizeOf(@TypeOf(a))) { return 1; }
            return a.next().unwrap();
        };
    )") == 1);
}

TEST_CASE("what a `gen fn` may not do is reported where it's written") {
    CHECK(helpers::raised("const f = fn(): void { yield 1; };", sema::error::ILLEGAL_CONTROL_FLOW));
    CHECK(helpers::raised("const g = gen fn(): i32 { return 1; };",
                          sema::error::RETURN_TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const parse = fn(): builtin.Option(i32) { return .{ .some = 1 }; };
        const g = gen fn(): i32 { yield parse()?; };
        pub const main = fn(): void { let mut it = g(); _ = it.next(); };
    )",
                          sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const g = gen fn(): i32 { errdefer {} yield 1; };
        pub const main = fn(): void { let mut it = g(); _ = it.next(); };
    )",
                          sema::error::ERRDEFER_IN_INFALLIBLE_FN));
    CHECK(helpers::raised("const g = gen fn(): i32 { defer { yield 2; } yield 1; };",
                          sema::error::DEFER_BODY_JUMP));
    CHECK(helpers::raised(R"(
        const g = gen fn(): void { };
        pub const main = fn(): void { _ = g(); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("a generic `gen fn` makes one generator per instance") {
    CHECK(helpers::compile_and_run(R"(
        const repeat = gen fn(comptime T: type, value: T, times: i32): T {
            let mut i: i32 = 0;
            while (i < times) {
                yield value;
                i += 1;
            }
        };
        const doubled = gen fn(x: auto): @TypeOf(x) {
            yield x;
            yield x + x;
        };

        pub const main = fn(): i32 {
            let mut ints = repeat(i32, 5, 3);
            let mut flags = repeat(bool, true, 2);
            let mut small = doubled(@as(u8, 4));
            let mut total: i32 = 0;
            while (ints.next()) |v| { total += v; }
            while (flags.next()) |f| { if (f) { total += 100; } }
            while (small.next()) |v| { total += @as(i32, v); }
            return total;
        };
    )") == 15 + 200 + 12);
}

TEST_CASE("a `gen fn` method keeps its receiver across each `yield`") {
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

        pub const main = fn(): i32 {
            let r = Range{ .lo = 1, .hi = 10 };
            let mut g = r.each(3);
            let mut sum: i32 = 0;
            while (g.next()) |v| { sum += v; }
            return sum;
        };
    )") == 1 + 4 + 7);
}

TEST_CASE("a `gen fn` takes a pack, each element kept in its frame") {
    CHECK(helpers::compile_and_run(R"(
        const each = gen fn(xs: i32...): i32 {
            unroll for (xs) |x| { yield x; }
        };

        pub const main = fn(): i32 {
            let mut g = each(4, 5, 6);
            let mut sum: i32 = 0;
            while (g.next()) |v| { sum = sum * 10 + v; }
            return sum - 400;
        };
    )") == 56);
}

TEST_CASE("a `gen fn` closure reads its environment from each resume") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut scale: i32 = 2;
            let scaled = gen fn(n: i32): i32 |&scale| {
                let mut i: i32 = 1;
                while (i <= n) {
                    yield i * scale;
                    i += 1;
                }
            };
            let mut g = scaled(3);
            let mut sum: i32 = 0;
            _ = g.next();
            scale = 10;
            while (g.next()) |v| { sum += v; }
            return sum; // 2, then 20 + 30
        };
    )") == 50);
}

TEST_CASE("a `gen fn` names the type it yields") {
    CHECK(helpers::raised(R"(
        const g = gen fn(): auto { yield 1; };
        pub const main = fn(): void { _ = g(); };
    )",
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A `gen fn` closure over compile-time memory runs only there") {
    CHECK(helpers::compile_and_run(R"(
        const step = fn(at: ^mut i32): void {
            let g = gen fn(): i32 |at| { yield *at; };
            let mut it = g();
            *at = it.next()! + 1;
        };
        const total = fn(): i32 {
            let mut n: i32 = 3;
            step(^mut n);
            return n;
        };
        const known = total();
        pub const main = fn(): i32 { return known; };
    )") == 4);

    // One that borrows a local reads what the local holds at each step
    CHECK(helpers::compile_and_run(R"(
        const total = fn(): i32 {
            let mut n: i32 = 3;
            let g = gen fn(): i32 |&n| { yield n; yield n; };
            let mut it = g();
            let first = it.next()!;
            n = 5;
            return first * 10 + it.next()!;
        };
        const known = total();
        pub const main = fn(): i32 { return known; };
    )") == 35);
}

TEST_CASE("What stores a frame that only compile time makes stays out of the program") {
    CHECK(helpers::compile_and_run(R"(
        const Doubled = fn(comptime G: type): type {
            return struct {
                inner: G,
                pub const next = fn(&mut self): i32 { return self.inner.next()! * 2; };
            };
        };
        const made = fn(at: ^mut i32): i32 {
            let g = gen fn(): i32 |at| { yield *at; };
            let mut it: Doubled(@TypeOf(g())) = .{ .inner = g() };
            return it.next();
        };
        const total = fn(): i32 {
            let mut n: i32 = 3;
            return made(^mut n);
        };
        const known = total();
        pub const main = fn(): i32 { return known; };
    )") == 6);
}

TEST_CASE("A `yield` in an operand asked for its type hands nothing back") {
    CHECK(helpers::compile_and_run(R"(
        const both = gen fn(): i32 {
            yield 1;
            const T = @TypeOf(blk: { yield 2; break :blk @as(u8, 3); });
            yield @as(i32, @sizeOf(T)) + 4;
        };
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (both()) |v| { s = s * 10 + v; }
            return s;
        };
    )") == 15);
}

TEST_CASE("A long chain of generators in each other's frames is measured once each") {
    std::string source{"const g0 = gen fn(): i32 { yield 1; };\n"};
    for (usize i{1}; i < 40; ++i) {
        source += fmt::format(
            "const g{} = gen fn(): i32 {{ for (g{}()) |v| {{ yield v; }} }};\n", i, i - 1);
    }
    source += "pub const main = fn(): i32 {\n"
              "    let mut s: i32 = 0;\n"
              "    for (g39()) |v| { s += v; }\n"
              "    return s;\n"
              "};\n";
    CHECK(helpers::compile_and_run(source) == 1);
}

TEST_CASE("A generator or future that measures its own frame is an error") {
    constexpr std::string_view MAIN{"pub const main = fn(): i32 { let g = ones(); return 1; };"};
    const auto                 body{GENERATE(
        "const ones = gen fn(): i32 { yield @intCast(i32, @sizeOf(@TypeOf(ones()))); };",
        "const ones = async fn(): i32 { return @intCast(i32, @alignOf(@TypeOf(ones()))); };",
        "const ones = gen fn(): i32 {"
        "    const P = struct { a: @TypeOf(ones()), b: u8 };"
        "    yield @intCast(i32, @offsetOf(P, \"b\"));"
        "};",
        "const ones = gen fn(): i32 { yield @intCast(i32, @sizeOf(@TypeOf(other()))); };"
        "const other = gen fn(): i32 { yield @intCast(i32, @sizeOf(@TypeOf(ones()))); };")};
    CAPTURE(body);
    CHECK(helpers::raised(fmt::format("{}\n{}", body, MAIN), sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("A generator whose closure keeps one of its own is an error") {
    CHECK(helpers::raised(R"(
        const ones = gen fn(): i32 {
            let g = ones();
            let f = fn(): i32 |move g| { _ = &g; return 1; };
            yield 1;
            yield f();
        };
        pub const main = fn(): i32 { let g = ones(); return 1; };
    )",
                          sema::error::TYPE_MISMATCH));

    SECTION("one of another function is kept") {
        CHECK(helpers::compile_and_run(R"(
            const other = gen fn(): i32 { yield 7; };
            const ones = gen fn(): i32 {
                let g = other();
                let f = fn(): i32 |move mut g| { return g.next().unwrap(); };
                yield 1;
                yield f();
            };
            pub const main = fn(): i32 {
                let mut s: i32 = 0;
                for (ones()) |v| { s = s * 10 + v; }
                return s;
            };
        )") == 17);
    }
}

TEST_CASE("A generator may name its own type where nothing in its body needs the size") {
    CHECK(helpers::compile_and_run(R"(
        const size = fn(comptime T: type): usize { return @sizeOf(T); };
        const ones = gen fn(): i32 {
            const P = struct { a: @TypeOf(ones()), b: u8 };
            const at: builtin.Option(^mut @TypeOf(ones())) = .none;
            yield if (at) |_| 1 else 2;
            yield @typeInfo(P).struct.fields.len;
            yield if (size(@TypeOf(ones())) > 0) 3 else 4;
        };
        pub const main = fn(): i32 {
            let mut s: i32 = 0;
            for (ones()) |v| { s = s * 10 + v; }
            return if (s == 223) 7 else 8;
        };
    )") == 7);
}

} // namespace ghoti::tests
