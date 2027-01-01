#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto diags(std::string_view source) -> helpers::resolve_result {
    return helpers::type_check_diags(source);
}

auto check(std::string_view source, std::string_view message) -> void {
    const auto found{diags(source)};
    INFO(fmt::format("{}", fmt::join(found.messages, "\n")));
    CHECK(found.message_contains(message));
}

auto accepts(std::string_view source) -> void {
    const auto found{diags(source)};
    INFO(fmt::format("{}", fmt::join(found.messages, "\n")));
    CHECK(found.messages.empty());
}

} // namespace

TEST_CASE("A capture clause sets how a closure takes what it lists") {
    SECTION("`&x` shares the original, so the closure sees later writes") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut n: i32 = 1;
                let get = fn(): i32 |&n| { return n; };
                n = 5;
                return get() - 5;
            };
        )") == 0);
    }

    SECTION("`x` keeps the value from when the closure is made") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut n: i32 = 1;
                let get = fn(): i32 |n| { return n; };
                n = 5;
                return get() - 1;
            };
        )") == 0);
    }

    SECTION("`mut x` keeps a copy the closure changes across calls") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut k: i32 = 1;
                let bump = fn(): i32 |mut k| { k += 1; return k; };
                if (bump() != 2 or bump() != 3) return 1;
                return k - 1;
            };
        )") == 0);
    }

    SECTION("`&mut x` writes the original") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut calls: usize = 0;
                let target: i32 = 4;
                let closer = fn(lhs: i32, rhs: i32): bool |&target, &mut calls| {
                    calls += 1;
                    return @abs(lhs - target) < @abs(rhs - target);
                };
                if (!closer(3, 9) or !closer(5, 0)) return 1;
                return @intCast(i32, calls) - 2;
            };
        )") == 0);
    }

    SECTION("`n = e` captures a value computed where the closure is made") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let base: i32 = 10;
                let add = fn(x: i32): i32 |off = base * 2, mut total = 0| {
                    total += x;
                    return total + off;
                };
                if (add(1) != 21) return 1;
                return add(2) - 23;
            };
        )") == 0);
    }

    SECTION("a shared capture and an owned copy mix") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut log: i32 = 0;
                let mut count: i32 = 0;
                let step = fn(): i32 |&log, mut count| { count += 1; return log + count; };
                log = 100;
                if (step() != 101 or step() != 102) return 1;
                return count;
            };
        )") == 0);
    }

    SECTION("nested closures borrow through an outer one's own copy") {
        CHECK(helpers::compile_and_run(R"(
            pub const main = fn(): i32 {
                let mut n: i32 = 1;
                let outer = fn(): i32 {
                    let inner = fn(): i32 |&n| { return n; };
                    return inner();
                };
                n = 3;
                let mut m: i32 = 1;
                let owner = fn(): i32 |mut m| {
                    let add = fn(): void |&mut m| { m += 10; };
                    add();
                    return m;
                };
                return outer() * 100 + owner() - 311;
            };
        )") == 0);
    }
}

TEST_CASE("Captures used as method receivers and large copies") {
    SECTION("a method taking `&mut self` borrows the receiver, one taking `&self` copies it") {
        CHECK(helpers::compile_and_run(R"(
            const C = struct {
                v: i32,
                pub const bump = fn(&mut self): void { self.v += 1; };
                pub const get = fn(&self): i32 { return self.v; };
            };
            const Outer = struct { pub c: C };
            const make = fn(): auto {
                let mut c: C = .{ .v = 7 };
                c.v += 1;
                return fn(): i32 { return c.get(); };
            };
            pub const main = fn(): i32 {
                let mut c: C = .{ .v = 1 };
                let go = fn(): i32 { c.bump(); return c.get(); };
                if (go() != 2 or c.v != 2) return 1;
                let mut o: Outer = .{ .c = .{ .v = 1 } };
                let deep = fn(): void { o.c.bump(); };
                deep();
                if (o.c.v != 2) return 2;
                return make()() - 8;
            };
        )") == 0);
    }

    SECTION("a large read-only capture is copied, so its closure can escape") {
        CHECK(helpers::compile_and_run(R"(
            const Big = struct { pub a: i64, pub b: i64, pub c: i64, pub d: i64 };
            const make = fn(): auto {
                let mut big = Big{ .a = 1, .b = 2, .c = 3, .d = 4 };
                big.a = 7;
                return fn(): i64 { return big.a + big.d; };
            };
            pub const main = fn(): i32 { return @intCast(i32, make()()) - 11; };
        )") == 0);
    }
}

TEST_CASE("Capture clauses at compile time, in generics and packs") {
    SECTION("every mode in a compile-time block") {
        CHECK(helpers::compile_and_run(R"(
            const run = fn(): i32 {
                comptime {
                    let mut n: i32 = 1;
                    let get = fn(): i32 |&n| { return n; };
                    n = 5;
                    let mut k: i32 = 1;
                    let bump = fn(): i32 |mut k| { k += 1; return k; };
                    let first = bump();
                    let second = bump();
                    let mut w: i32 = 0;
                    let set = fn(): void |&mut w| { w = 7; };
                    set();
                    let snap = fn(): i32 |k| { return k; };
                    let doubled = fn(): i32 |x = n * 2| { return x; };
                    return get() * 1000 + first * 100 + second * 10 + w + snap() + doubled();
                }
            };
            pub const main = fn(): i32 { return run() - 5248; };
        )") == 0);
    }

    SECTION("a generic closure, a copied local generic, and an owned pack") {
        CHECK(helpers::compile_and_run(R"(
            const generic_closure = fn(): i32 {
                let mut base: i32 = 1;
                let add = fn(x: auto): i32 |&base| { return @intCast(i32, x) + base; };
                base = 10;
                return add(@as(u8, 2)) + add(@as(i64, 3));
            };
            const local_generic = fn(): auto {
                let mut t: i32 = 5;
                t += 1;
                let g = fn(x: auto): i32 { return @intCast(i32, x) + t; };
                return fn(): i32 |g| { return g(@as(u8, 1)); };
            };
            const packs = fn(rest...): i32 {
                let sum = fn(): i32 |mut rest| { return rest[0] + rest[1]; };
                return sum() * 10 + sum();
            };
            pub const main = fn(): i32 {
                if (generic_closure() != 25) return 1;
                if (local_generic()() != 7) return 2;
                return packs(@as(i32, 1), @as(i32, 2)) - 33;
            };
        )") == 0);
    }
}

TEST_CASE("A copy whose original changes before the closure runs is an error") {
    SECTION("a use after the write") {
        check("pub const f = fn(): i32 { let mut n: i32 = 1; let get = fn(): i32 { return n; }; "
              "n = 5; return get(); };",
              "'n' was copied into 'get' when 'get' was made, so 'get' won't see this write");
    }

    SECTION("a use earlier in a loop around the write") {
        check("pub const f = fn(): i32 { let mut n: i32 = 1; let get = fn(): i32 { return n; }; "
              "let mut s: i32 = 0; while (s < 3) : (s += 1) { s += get(); n = 5; } return s; };",
              "won't see this write");
    }

    SECTION("a method that takes `&mut self` (#1093)") {
        constexpr std::string_view COUNTER{
            "const C = struct { pub n: i32, "
            "pub const bump = fn(&mut self): void { self.n += 1; }; "
            "pub const peek = fn(&self): i32 { return self.n; }; "
            "pub const touch = fn(&mut? self): &mut? i32 { return &mut? self.n; }; };\n"};
        const auto with_counter{[&](std::string_view capture, std::string_view body) {
            return fmt::format("{}pub const f = fn(c0: C): i32 {{ let mut c: C = c0; let get = "
                               "fn(): i32 {} {{ return c.n; }}; {} return get(); }};",
                               COUNTER,
                               capture,
                               body);
        }};
        check(with_counter("", "c.bump();"),
              "'c' was copied into 'get' when 'get' was made, so 'get' won't see this write");
        check(with_counter("", "_ = c.touch();"), "won't see this write");

        // A method that only reads, or a capture listed as shared, is fine
        accepts(with_counter("", "_ = c.peek();"));
        accepts(with_counter("|&c|", "c.bump();"));
    }

    SECTION("a deferred write runs as the scope exits, past every use of the closure") {
        accepts("pub const f = fn(): i32 { let mut n: i32 = 1; defer n = 0; let get = fn(): i32 "
                "{ return n; }; if (get() > 3) { return 0; } return get(); };");
        check("pub const f = fn(): i32 { let mut n: i32 = 1; let get = fn(): i32 { return n; }; "
              "let mut s: i32 = 0; while (s < 3) : (s += 1) { defer n = 5; s += get(); } "
              "return s; };",
              "won't see this write");
    }

    SECTION("listing the capture, a closure no longer used, or one made in the loop is fine") {
        accepts("pub const f = fn(): i32 { let mut n: i32 = 1; let get = fn(): i32 |n| { return "
                "n; }; n = 5; return get(); };");
        accepts("pub const f = fn(): i32 { let mut n: i32 = 1; let get = fn(): i32 { return n; }; "
                "let y = get(); n = 5; return y; };");
        accepts(
            "pub const f = fn(): i32 { let mut s: i32 = 0; let mut n: i32 = 1; while (s < 3) "
            ": (s += 1) { let get = fn(): i32 { return n; }; s += get(); n = 5; } return s; };");
    }
}

TEST_CASE("A closure may capture a `void` value, beside others") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(comptime T: type, x: T, n: i32): i32 {
            let f = fn(m: i32): i32 { _ = x; return n + m; };
            let g = fn(): i32 |x, n| { _ = x; return n * 2; };
            return f(1) + g();
        };
        pub const main = fn(): i32 { return apply(void, {}, 3) + apply(u8, 7, 4); };
    )") == (3 + 1 + 6) + (4 + 1 + 8));
}

TEST_CASE("A copied capture that is a reference is written through as the reference allows") {
    CHECK(helpers::compile_and_run(R"(
        const P = struct { x: i32, mut hits: i32 };
        const bump = fn(p: &P): i32 {
            let g = fn(): void |p| { p.hits += 3; };
            g();
            return p.hits;
        };
        const set = fn(p: &mut P): i32 {
            let g = fn(): void |p| { p.x = 40; };
            g();
            return p.x;
        };
        pub const main = fn(): i32 {
            let mut p: P = .{ .x = 1, .hits = 0 };
            return bump(&p) + set(&mut p);
        };
    )") == 3 + 40);

    check("const P = struct { x: i32 }; pub const f = fn(p: &P): void { let g = fn(): void |p| "
          "{ p.x = 2; }; g(); };",
          "Cannot assign to a field of constant memory");
    check("const P = struct { x: i32 }; pub const f = fn(): void { let mut p: P = .{ .x = 1 }; "
          "let g = fn(): void |p| { p.x = 2; }; g(); };",
          "'p' is captured by copy, so the closure can't write a part of it; capture 'mut p'");
    check("pub const f = fn(): void { let mut a: [2]i32 = .{ 1, 2 }; let g = fn(): void |a| "
          "{ a[0] = 5; }; g(); };",
          "'a' is captured by copy, so the closure can't write a part of it");
    check("const P = struct { x: i32 }; pub const f = fn(): void { let mut p: P = .{ .x = 1 }; "
          "let g = fn(): void |&p| { p.x = 2; }; g(); };",
          "'p' is captured shared read-only, so the closure can't write a part of it");
    check("pub const f = fn(s: []i32): void { let g = fn(): void |s| { s[0] = 5; }; g(); };",
          "Cannot assign to an element of a non-mutable array or slice");
}

TEST_CASE("Capture clauses report misuse") {
    SECTION("writing a copy or a shared capture") {
        check("pub const f = fn(): void { let mut n: i32 = 1; let g = fn(): void |n| { n = 2; }; "
              "g(); };",
              "'n' is captured by copy; capture 'mut n'");
        check("pub const f = fn(): void { let mut n: i32 = 1; let g = fn(): void |&n| { n = 2; }; "
              "g(); };",
              "'n' is captured shared read-only");
        check("pub const f = fn(): void { let g = fn(): void |n = 1| { n = 2; }; g(); };",
              "'n' is captured by copy");
    }

    SECTION("`&mut` of something the closure can't write") {
        check("pub const f = fn(): void { let n: i32 = 1; let g = fn(): void |&mut n| { n = 2; }; "
              "g(); };",
              "Cannot capture 'n' by '&mut'");
        check("pub const f = fn(p: i32): void { let g = fn(): void |&mut p| { p = 2; }; g(); };",
              "a closure can't write a parameter");
    }

    SECTION("names that aren't captures") {
        check("pub const f = fn(): void { let mut n: i32 = 1; let g = fn(): void |n| { }; g(); n "
              "= 2; };",
              "'n' is listed in the capture clause, but the closure never uses it");
        check("pub const f = fn(): i32 { const N: i32 = 1; let g = fn(): i32 |N| { return N; }; "
              "return g(); };",
              "'N' is known at compile time");
        check("pub const f = fn(): void { let n: i32 = 1; let g = fn(): i32 |n, &n| { return n; }; "
              "};",
              "'n' is listed twice");
        check("pub const g = fn(): i32 |x| { return 0; };",
              "A capture clause takes values from an enclosing function");
    }

    SECTION("a borrow that escapes names what to copy") {
        check("pub const f = fn(): auto { let mut n: i32 = 1; return fn(): i32 |&n| { return n; }; "
              "};",
              "This returns a borrow of `n`, which ends with the function; list `n` in the "
              "closure's capture clause to copy it");
    }

    SECTION("a pack has no place to share") {
        check("pub const f = fn(rest...): usize { let g = fn(): usize |&rest| { return rest.len; "
              "}; return g(); };\npub const h = fn(): usize { return f(1, 2); };",
              "A pack has no single place to share");
    }
}

TEST_CASE("A `&x` capture of a value is shared at compile time as it is at runtime (#1424)") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(f: impl Fn(v: &i32): bool, v: i32): bool { return f(&v); };
        const same = fn(key: i32, other: i32): bool {
            return apply(fn(v: &i32): bool |&key| { return v == key; }, other);
        };
        const CT = same(3, 3);
        pub const main = fn(): i32 {
            return @intFromBool(i32, CT) + @intFromBool(i32, same(1, 2)) * 2;
        };
    )") == 1);

    // A struct parameter and a `let`, in a function that runs at compile time and at runtime
    CHECK(helpers::compile_and_run(R"(
        const Pair = struct { a: i32, b: i32 };
        const apply = fn(f: impl Fn(v: &i32): i32, v: i32): i32 { return f(&v); };
        const sum = fn(p: Pair, n: i32, extra: i32): i32 {
            let local = n * 2;
            return apply(
                fn(v: &i32): i32 |&p, &local, &extra| { return v + p.a + p.b + local + extra; },
                n,
            );
        };
        const CT = sum(.{ .a = 1, .b = 2 }, 3, 4);
        pub const main = fn(): i32 { return CT + sum(.{ .a = 1, .b = 2 }, 3, 4); };
    )") == 32);

    CHECK(helpers::compile_and_run(R"(
        const f = fn(key: i32): i32 {
            let g = fn(): i32 |&key| { return key + 1; };
            return g();
        };
        const CT = f(3);
        pub const main = fn(): i32 { return CT + f(4); };
    )") == 9);
}

TEST_CASE("A closure borrowing a `let mut` runs at compile time through `impl Fn` (#1428)") {
    CHECK(helpers::compile_and_run(R"(
        const apply = fn(h: impl Fn(): i32): i32 { return h(); };
        const f = fn(key: i32): i32 {
            let mut k = key;
            k = 5;
            return apply(fn(): i32 |&k| { return k + 1; });
        };
        const CT = f(3);
        pub const main = fn(): i32 { return CT + f(3); };
    )") == 12);

    CHECK(helpers::compile_and_run(R"(
        const apply = fn(h: impl Fn(): i32): i32 { return h(); };
        const f = fn(key: i32): i32 {
            let mut k = key;
            let n = apply(fn(): i32 |&mut k| { k += 10; return k; });
            return n + k;
        };
        const CT = f(3);
        pub const main = fn(): i32 { return CT + f(1); };
    )") == 26 + 22);
}

TEST_CASE("A `mut x` capture keeps its state across calls through a parameter (#1430)") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(h: impl Fn(): i32): i32 { return h() + h(); };
        const any = fn(h: auto): i32 { return h() + h(); };
        const pass = fn(h: impl Fn(): i32): i32 { return twice(h); };
        const looped = fn(h: impl Fn(): i32, n: usize): i32 {
            let mut total: i32 = 0;
            for (0..n) |i| {
                if (i != 1) { total += h(); }
            }
            return total;
        };
        const at_compile_time = fn(): i32 {
            let key: i32 = 3;
            return twice(fn(): i32 |mut key| { key += 1; return key; });
        };
        const CT = at_compile_time();
        pub const main = fn(): i32 {
            let key: i32 = 3;
            if (twice(fn(): i32 |mut key| { key += 1; return key; }) != 9) { return 1; }
            if (any(fn(): i32 |mut key| { key += 1; return key; }) != 9) { return 2; }
            if (pass(fn(): i32 |mut key| { key += 1; return key; }) != 9) { return 3; }
            if (looped(fn(): i32 |mut key| { key += 1; return key; }, 3) != 9) { return 4; }
            if (CT != 9) { return 5; }

            // The caller's closure is its own copy, which the callee's calls don't advance
            let counter = fn(): i32 |mut key| { key += 1; return key; };
            if (twice(counter) != 9) { return 6; }
            return counter();
        };
    )") == 4);
}

TEST_CASE("A closure inside changes the copy its enclosing closure keeps of a `let`") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let m = 5;
            let owner = fn(): i32 |mut m| {
                let add = fn(): void { m += 1; };
                let more = fn(): void |&mut m| { m += 10; };
                add();
                more();
                return m;
            };
            return owner() + owner() + m;
        };
    )") == 48);
}

TEST_CASE("What is known at compile time has no copy for a closure to change") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let m = fn(): i32 { return 1; };
            let owner = fn(): i32 |mut m| {
                let inner = fn(): i32 |&mut m| { return m(); };
                return inner();
            };
            return owner();
        };
    )",
                          sema::error::ILLEGAL_CLOSURE_CAPTURE));
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            const m: i32 = 5;
            let owner = fn(): i32 |mut m| {
                let add = fn(): void |&mut m| { m += 1; };
                add();
                return m;
            };
            return owner();
        };
    )",
                          sema::error::ILLEGAL_CLOSURE_CAPTURE));
}

TEST_CASE("A closure in a module-level constant's block may use what it captures in any branch") {
    CHECK(helpers::compile_and_run(R"(
        const picked = blk: {
            const k: i32 = 7;
            let f = fn(n: i32): i32 { return if (n < 2) 1 else k; };
            break :blk f;
        };
        const matched = blk: {
            const k: i32 = 9;
            break :blk fn(n: i32): i32 { return match (n) { 1 => 2, _ => k }; };
        };
        pub const main = fn(): i32 { return picked(4) * 10 + matched(1) + matched(3); };
    )") == 81);
}

TEST_CASE("A function in a module-level constant's block may call itself by its name") {
    CHECK(helpers::compile_and_run(R"(
        const fact = blk: {
            let f = fn(n: i32): i32 { return if (n < 2) 1 else n * f(n - 1); };
            break :blk f;
        };
        const known = blk: {
            let f = fn(n: i32): i32 { return if (n < 2) 1 else n * f(n - 1); };
            break :blk f(5);
        };
        const generic = blk: {
            let f = fn(n: auto): i32 { return if (n < 2) 1 else 2 + f(n - 1); };
            break :blk f;
        };
        const both = blk: {
            let k: i32 = 3;
            let f = fn(n: i32): i32 { return if (n < 2) k else n * f(n - 1); };
            break :blk f;
        };
        pub const main = fn(): i32 {
            return fact(4) + known + generic(@as(i32, 3)) + both(2);
        };
    )") == 155);

    // Handed on at compile time, where it is copied
    CHECK(helpers::compile_and_run(R"(
        const fact = blk: {
            let f = fn(n: i32): i32 { return if (n < 2) 1 else n * f(n - 1); };
            break :blk f;
        };
        const run = fn(comptime f: auto): i32 { return f(4); };
        pub const main = fn(): i32 {
            const k: i32 = 2;
            let local = fn(n: i32): i32 { return if (n < 2) k else n * local(n - 1); };
            return run(fact) + run(local);
        };
    )") == 72);
}

TEST_CASE("A closure's signature asks the type of what it captures") {
    CHECK(helpers::compile_and_run(R"(
        const pack = fn(args...): i32 {
            let first = fn(): @TypeOf(args[0]) { return args[0]; };
            let count = fn(x: auto): [args.len]@TypeOf(x) { return .{ x, x }; };
            return first() + count(3)[1];
        };
        pub const main = fn(): i32 {
            let n: i32 = 3;
            const T = fn(x: @TypeOf(n)): @TypeOf(n);
            let plain = fn(x: @TypeOf(n)): @TypeOf(n) { return x + n; };
            let shared = fn(x: @TypeOf(n)): @TypeOf(n) |&n| { return x + n; };
            let kept = fn(x: @TypeOf(n)): @TypeOf(n) |mut n| { n += x; return n; };
            let made = fn(x: auto): @TypeOf(n) { return x + n; };
            let thin: T = fn(x: i32): i32 { return x; };
            let seven: i32 = 7;
            _ = kept(1);
            return plain(1) + shared(2) + kept(3) + made(4) + thin(5) + pack(seven, true);
        };
    )") == 38);
}

TEST_CASE("A closure in a type that captures a pack reads its own captures") {
    CHECK(helpers::compile_and_run(R"(
        const Make = fn(comptime args...): type {
            return struct {
                const f = fn(): usize {
                    const k: usize = 3;
                    const g = fn(): usize { return k; };
                    return g() + args.len;
                };
            };
        };
        pub const main = fn(): i32 { return if (Make(1, 2).f() == 5) 0 else 1; };
    )") == 0);
}

} // namespace ghoti::tests
