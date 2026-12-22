#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("A test-only source with no pub main compiles and all tests pass") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "always passes" {
            let x = 1 + 1;
            _ = x;
        }

        test "also always passes" {
            let y = 2 + 2;
            _ = y;
        }
    )") == 0);
}

TEST_CASE("A named test of a `self` method inside its struct compiles whatever the order (#1030)") {
    CHECK(helpers::compile_and_run_tests(R"(
        const S = struct {
            x: usize,
            pub const get = fn(self): usize { return self.x; };
            pub const bump = fn(&mut self): void { self.x += 1; };

            test get {
                let s = S{ .x = 3 };
                @expect(s.get() == 3);
            }

            test bump {
                let mut s = S{ .x = 3 };
                s.bump();
                @expect(s.x == 4);
            }

            test S "inside" {
                const Inner = struct {
                    v: i32,
                };
                _ = Inner{ .v = 1 };
            }

            const Nested = struct {
                y: usize,
                pub const twice = fn(self): usize { return self.y * 2; };

                test twice {
                    let n = Nested{ .y = 4 };
                    @expect(n.twice() == 8);
                }
            };
        };
    )") == 0);
}

TEST_CASE("Test with passing @expect and @require passes") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "assertions pass" {
            @expect(1 + 1 == 2);
            @require(2 + 2 == 4);
        }
    )") == 0);
}

TEST_CASE("Test with failing @require returns failure status without aborting process") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "failing require" {
            @require(1 + 1 == 3);
        }
    )") != 0);
}

TEST_CASE("`defer` is allowed in a test block and runs at block exit") {
    SECTION("a harmless defer does not disturb a passing test") {
        CHECK(helpers::compile_and_run_tests(R"(
            test "defer after asserts" {
                let mut x: i32 = 0;
                defer x = 1;
                @expect(x == 0);
            }
        )") == 0);
    }
    SECTION("a deferred assertion actually executes") {
        CHECK(helpers::compile_and_run_tests(R"(
            test "deferred require fails the test" {
                defer @require(1 + 1 == 3);
                @expect(true);
            }
        )") != 0);
    }
}

TEST_CASE("Test with @src compiles and executes properly") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "src location check" {
            let loc = @src();
            _ = loc;
        }
    )") == 0);
}

TEST_CASE("@src reports the 1-based line and column of the builtin") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "src location is 1-based" {
            let loc = @src();
            @require(loc.line == 3);
            @require(loc.column == 23);
        }
    )") == 0);
}

namespace {

// Byte comparisons for the test programs, which don't import std
constexpr std::string_view TEXT_HELPERS{R"(
    const same = fn(a: []u8, b: []u8): bool {
        if (a.len != b.len) return false;
        for (a, 0..) |c, i| { if (c != b[i]) return false; }
        return true;
    };
    const ends_with = fn(a: []u8, b: []u8): bool {
        if (b.len > a.len) return false;
        return same(a[a.len - b.len..a.len], b);
    };
)"};

} // namespace

TEST_CASE("@src names the function it is in") {
    CHECK(helpers::compile_and_run_tests(std::string{TEXT_HELPERS} + R"(
        const outside = @src();
        const here = fn(): builtin.SourceLocation { return @src(); };
        const S = struct {
            pub const at = fn(): builtin.SourceLocation { return @src(); };
        };
        test "src names its function" {
            @require(ends_with(here().function.unwrap(), ".here"));
            @require(ends_with(S.at().function.unwrap(), ".S.at"));
            @require(outside.function.is_none());
        }
    )") == 0);
}

TEST_CASE("A failed check's handler receives the function it failed in") {
    CHECK(helpers::compile_and_run(std::string{TEXT_HELPERS} + R"(
        let mut seen: i32 = 0;
        pub const assert_handler = fn(_: []u8, loc: builtin.SourceLocation): void {
            if (loc.function) |f| { if (ends_with(f, ".check")) { seen = 1; } }
        };
        const check = fn(x: i32): void { @assert(x > 0, "x must be positive"); };
        pub const main = fn(): i32 {
            let mut v: i32 = -1;
            v += 0;
            check(v);
            return seen;
        };
    )") == 1);
}

TEST_CASE("@fail fails the test, and nothing after it runs") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "always fails" { @fail("never meant to pass"); }
    )") != 0);
    CHECK(helpers::compile_and_run_tests(R"(
        @[testing] const positive = fn(x: i32): i32 {
            if (x > 0) return x;
            @fail("not positive");
        };
        test "only the passing path runs" { @expect(positive(3) == 3); }
    )") == 0);
    helpers::expect_compile_error("pub const main = fn(): i32 { @fail(); return 0; };");
}

TEST_CASE("`?` in a test block fails the test on a residual, like `try` in Zig (#596)") {
    constexpr std::string_view helpers_src{R"(
        const R = union(enum) { ok: i32, err: i32 };
        impl builtin.Unwrappable for R {
            const Output = i32;
            const Residual = i32;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, i32) {
                return match (self) {
                    .ok(|&mut? v|) => .{ .@"continue" = v },
                    .err(|e|) => .{ .@"break" = e },
                };
            };
        }
        const O = union(enum) { some: i32, none: void };
        impl builtin.Unwrappable for O {
            const Output = i32;
            const Residual = void;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, void) {
                return match (self) {
                    .some(|&mut? v|) => .{ .@"continue" = v },
                    .none => .{ .@"break" = {} },
                };
            };
        }
        const half = fn(n: i32): R {
            return if (@rem(n, 2) == 0) .{ .ok = @divExact(n, 2) } else .{ .err = n };
        };
        const first = fn(xs: []i32): O {
            return if (xs.len > 0) .{ .some = xs[0] } else .{ .none = {} };
        };
    )"};
    CHECK(helpers::compile_and_run_tests(std::string{helpers_src} + R"(
        test "payloads pass through" {
            let mut n: i32 = 8;
            n = n;
            let xs = [_]i32{ 3 };
            @expect(half(n)? + first(xs[..])? == 7);
        }
    )") == 0);
    CHECK(helpers::compile_and_run_tests(std::string{helpers_src} + R"(
        test "an error fails" {
            let mut n: i32 = 7;
            n = n;
            _ = half(n)?;
        }
    )") != 0);
    CHECK(helpers::compile_and_run_tests(std::string{helpers_src} + R"(
        test "an empty optional fails" {
            let xs = [_]i32{ 3 };
            let mut k: usize = 0;
            k = k;
            _ = first(xs[0..k])?;
        }
    )") != 0);
    // A residual known at compile time fails there, as `@fail` does
    helpers::expect_compile_error(std::string{helpers_src} + R"(
        test "a known error" { const h = half(7)?; @expect(h == 0); }
    )");
}

TEST_CASE("A test named by what it tests reports the qualified name") {
    CHECK(helpers::compile_and_run_tests(R"(
        const tail_is = fn(a: []u8, b: []u8): bool {
            if (b.len > a.len) return false;
            for (b, 0..) |c, i| { if (a[a.len - b.len + i] != c) return false; }
            return true;
        };
        const S = struct {
            v: i32,
            const hidden = fn(): i32 { return 7; };
            pub const get = fn(self): i32 { return self.v; };

            test get "reads the field" { @expect(get(.{ .v = 3 }) == 3); }
            test "sees private members" { @expect(hidden() == 7); }
        };
        test S.get "through the type" { @expect(S.get(.{ .v = 4 }) == 4); }

        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            _ = args;
            let mut named: i32 = 0;
            for (tests) |t| {
                if (tail_is(t.name, ".S.get: reads the field")) { named += 1; }
                if (tail_is(t.name, ".S: sees private members")) { named += 10; }
                if (tail_is(t.name, ".S.get: through the type")) { named += 100; }
                if (!t.func()) { return 1; }
            }
            return named;
        };
    )") == 111);
}

TEST_CASE("The program's own `test_runner` runs instead of the default") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "ignored test" {
            @require(false);
        }

        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            _ = args;
            _ = tests;
            return 77;
        };
    )") == 77);
}

TEST_CASE("The overriding `test_runner` receives the test metadata slice") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "test one" {
            @expect(true);
        }

        test "test two" {
            @expect(true);
        }

        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            _ = args;
            if (tests.len == 2) {
                return 42;
            }
            return 1;
        };
    )") == 42);
}

TEST_CASE("The overriding `test_runner` invokes a test function pointer directly") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "successful test" {
            @expect(1 + 1 == 2);
        }

        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            _ = args;
            if (tests.len == 1) {
                let ok = tests[0].func();
                if (ok) {
                    return 0;
                }
            }
            return 99;
        };
    )") == 0);
}

TEST_CASE("The overriding `test_runner` can walk the argv slice") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "noop" {
            @expect(true);
        }

        pub const test_runner = fn(args: [][:0]u8, tests: []builtin.Test): i32 {
            _ = tests;
            let mut total: usize = 0;
            for (args) |arg| {
                total = total + arg.len;
            }
            _ = total;
            return 0;
        };
    )") == 0);
}

TEST_CASE("The default runner counts failing tests") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "pass" { @expect(true); }
        test "fail one" { @expect(false); }
        test "fail two" { @require(1 == 2); }
    )") == 2);
}

TEST_CASE("@skip short-circuits a test and it does not count as a failure") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "skipped" {
            @skip("not ready");
            @require(false);
        }
        test "also skipped, no message" {
            @skip();
            @expect(1 == 2);
        }
        test "runs" { @expect(true); }
    )") == 0);
}

TEST_CASE("@skip in one test does not hide a real failure in another") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "skipped" { @skip("later"); }
        test "genuinely fails" { @require(false); }
    )") == 1);
}

TEST_CASE("A `@[testing]` helper's @expect fails its test without stopping it") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut reached = false;
        @[testing]
        const check_eq = fn(a: auto, b: auto): void { @expect(a == b); };

        test "fails, then keeps going" {
            check_eq(1, 2);
            check_eq(3u8, 3u8);
            reached = true;
        }
        test "passes" { check_eq(4, 4); }
        test "kept going" { @expect(reached); }
    )") == 1);
}

TEST_CASE("A test check's runtime message is computed only when it fails") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut built: i32 = 0;
        let mut seen: usize = 0;
        pub const expect_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen += msg.len;
        };
        pub const require_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen += msg.len * 100;
        };
        const describe = fn(text: []u8): []u8 {
            built += 1;
            return text;
        };

        test "passing checks build no message" {
            let mut x: i32 = 3;
            @expect(x == 3, describe("never"));
            @require(x == 3, describe("never"));
        }
        test "failing checks build theirs" {
            let mut x: i32 = 3;
            let held = @expect(x == 4, describe("abc"));
            @expect(!held);
            @require(x == 4, describe("de"));
            built += 100;
        }
        test "counts" {
            @expect(built == 2);
            @expect(seen == 203);
        }
    )") == 1);
}

TEST_CASE("@skip and @fail pass a runtime message to their handlers") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut seen: usize = 0;
        pub const skip_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen += msg.len;
        };
        pub const require_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            seen += msg.len * 100;
        };

        test "skipped with a runtime message" {
            let mut why: []u8 = "abc";
            why = why;
            @skip(why);
        }
        test "failed with a runtime message" {
            let mut why: []u8 = "de";
            why = why;
            @fail(why);
        }
        test "counts" { @expect(seen == 203); }
    )") == 1);
}

TEST_CASE("@skip and @fail reject a message that isn't a []u8") {
    const auto source{GENERATE(std::string_view{"test \"t\" { let mut m: i32 = 1; @skip(m); }"},
                               std::string_view{"test \"t\" { let mut m: i32 = 1; @fail(m); }"})};
    CAPTURE(source);

    const auto diags{helpers::type_check_diags(source)};
    REQUIRE(diags.codes.size() == 1);
    CHECK(diags.codes[0] == sema::error::MESSAGE_NOT_TEXT);
}

TEST_CASE("@require in a nested `@[testing]` helper stops its test") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut reached = false;
        @[testing]
        const must = fn(ok: bool): i32 {
            @require(ok);
            return 7;
        };
        @[testing]
        const nested = fn(ok: bool): void {
            let v = must(ok);
            @expect(v == 7);
        };

        test "passes" { nested(true); }
        test "fails at the require" {
            nested(false);
            reached = true;
        }
        test "stopped" { @expect(!reached); }
    )") == 1);
}

TEST_CASE("@skip in a `@[testing]` helper skips its test") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut reached = false;
        @[testing]
        const skip_unless = fn(ready: bool): void {
            if (!ready) { @skip("not ready"); }
        };

        test "skipped" {
            skip_unless(false);
            reached = true;
            @require(false);
        }
        test "stopped" { @expect(!reached); }
    )") == 0);
}

TEST_CASE("A check without a message passes an empty one to its handler") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut expected: usize = 99;
        let mut required: usize = 99;
        let mut skipped: usize = 99;
        let mut asserted: usize = 99;
        pub const expect_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            expected = msg.len;
        };
        pub const require_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            required = required * 100 + msg.len;
        };
        pub const skip_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            skipped = msg.len;
        };
        pub const assert_handler = fn(msg: []u8, _: builtin.SourceLocation): void {
            asserted = msg.len;
        };

        test "expects" { let mut ok = false; ok = !ok; @expect(!ok); }
        test "requires" { let mut ok = false; ok = !ok; @require(!ok); }
        test "fails" { @fail(); }
        test "skips" { @skip(); }
        test "asserts" { let mut ok = false; ok = !ok; @assert(!ok); }
        test "lengths" {
            @expect(expected == 0);
            @expect(required == 990000);
            @expect(skipped == 0);
            @expect(asserted == "assertion failed".len);
        }
    )") == 3);
}

TEST_CASE("A closure in a test gives up on it like a `@[testing]` function") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut reached: i32 = 0;

        test "passes" {
            let check = fn(x: i32): i32 { @require(x == 1); return x + 1; };
            @expect(check(1) == 2);
        }
        test "requires in one returning a value" {
            let check = fn(x: i32): i32 { @require(x == 1); return x + 1; };
            _ = check(2);
            reached += 1;
        }
        test "skips in one returning nothing" {
            let leave = fn(): void { @skip("later"); };
            leave();
            reached += 1;
            @require(false);
        }
        test "stopped" { @expect(reached == 0); }
    )") == 1);
}

TEST_CASE("A `@[testing]` generator that gives up on its test finishes") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut seen: i32 = 0;
        @[testing]
        const must = fn(ok: bool): i32 { @require(ok); return 1; };
        @[testing]
        const direct = gen fn(limit: i32): i32 {
            let mut i: i32 = 0;
            loop {
                @require(i < limit);
                yield i;
                i += 1;
            }
        };
        @[testing]
        const nested = gen fn(limit: i32): i32 {
            let mut i: i32 = 0;
            loop {
                yield must(i < limit);
                i += 1;
            }
        };

        test "requires in its own body" {
            let mut items = direct(2);
            while (items.next()) |_| { seen += 1; }
        }
        test "requires in what it calls" {
            let mut items = nested(3);
            while (items.next()) |_| { seen += 10; }
        }
        test "stopped" { @expect(seen == 32); }
    )") == 2);
}

} // namespace ghoti::tests
