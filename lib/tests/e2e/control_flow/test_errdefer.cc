#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view RESULT_PRELUDE = R"(
const Result = builtin.Result;
const Option = builtin.Option;
)";

} // namespace

TEST_CASE("errdefer executes on `?` error propagation") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const fail = fn(x: i32): R {
            return if (x < 0) R{ .err = 5 }; else R{ .ok = x };
        };
        const run = fn(x: i32, log: ^mut i32): R {
            errdefer *log = 42;
            let v = fail(x)?;
            return R{ .ok = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = -1;
            let mut log: i32 = 0;
            _ = run(x, ^mut log);
            return log;
        };
    )") == 42);
}

TEST_CASE("errdefer does not execute on success") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const succeed = fn(x: i32): R {
            return if (x < 0) R{ .err = 5 }; else R{ .ok = x };
        };
        const run = fn(x: i32, log: ^mut i32): R {
            errdefer *log = 42;
            let v = succeed(x)?;
            return R{ .ok = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = 10;
            let mut log: i32 = 0;
            _ = run(x, ^mut log);
            return log;
        };
    )") == 0);
}

TEST_CASE("defer and errdefer interleave in LIFO order") {
    SECTION("on error path, both defer and errdefer run in reverse order") {
        CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
            const R = Result(i32, i32);
            const fail = fn(x: i32): R {
                return if (x < 0) R{ .err = 9 }; else R{ .ok = x };
            };
            const run = fn(x: i32, log: ^mut i32): R {
                defer *log = *log * 10 + 1;
                errdefer *log = *log * 10 + 2;
                defer *log = *log * 10 + 3;
                let v = fail(x)?;
                return R{ .ok = v };
            };
            pub const main = fn(): i32 {
                let mut x: i32 = -1;
                let mut log: i32 = 0;
                _ = run(x, ^mut log);
                return log - 300; // 3, then 2, then 1 -> 321
            };
        )") == 21);
    }

    SECTION("on success path, only plain defers run in reverse order") {
        CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
            const R = Result(i32, i32);
            const succeed = fn(x: i32): R {
                return if (x < 0) R{ .err = 9 }; else R{ .ok = x };
            };
            const run = fn(x: i32, log: ^mut i32): R {
                defer *log = *log * 10 + 1;
                errdefer *log = *log * 10 + 2;
                defer *log = *log * 10 + 3;
                let v = succeed(x)?;
                return R{ .ok = v };
            };
            pub const main = fn(): i32 {
                let mut x: i32 = 9;
                let mut log: i32 = 0;
                _ = run(x, ^mut log);
                return log; // 3, then 1 -> 31
            };
        )") == 31);
    }
}

TEST_CASE("errdefer by-value capture receives error payload") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const fail = fn(x: i32): R {
            return if (x < 0) R{ .err = 77 }; else R{ .ok = x };
        };
        const run = fn(x: i32, log: ^mut i32): R {
            errdefer |e| *log = e;
            let v = fail(x)?;
            return R{ .ok = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = -1;
            let mut log: i32 = 0;
            _ = run(x, ^mut log);
            return log;
        };
    )") == 77);
}

TEST_CASE("errdefer discard capture works") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const fail = fn(x: i32): R {
            return if (x < 0) R{ .err = 1 }; else R{ .ok = x };
        };
        const run = fn(x: i32, log: ^mut i32): R {
            errdefer |_| *log = 99;
            let v = fail(x)?;
            return R{ .ok = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = -1;
            let mut log: i32 = 0;
            _ = run(x, ^mut log);
            return log;
        };
    )") == 99);
}

TEST_CASE("errdefer alias captures read error payload") {
    SECTION("reference capture") {
        CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
            const R = Result(i32, i32);
            const fail = fn(x: i32): R {
                return if (x < 0) R{ .err = 55 }; else R{ .ok = x };
            };
            const run = fn(x: i32, log: ^mut i32): R {
                errdefer |&e| *log = e;
                let v = fail(x)?;
                return R{ .ok = v };
            };
            pub const main = fn(): i32 {
                let mut x: i32 = -1;
                let mut log: i32 = 0;
                _ = run(x, ^mut log);
                return log;
            };
        )") == 55);
    }

    SECTION("pointer capture") {
        CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
            const R = Result(i32, i32);
            const fail = fn(x: i32): R {
                return if (x < 0) R{ .err = 66 }; else R{ .ok = x };
            };
            const run = fn(x: i32, log: ^mut i32): R {
                errdefer |^p| *log = *p;
                let v = fail(x)?;
                return R{ .ok = v };
            };
            pub const main = fn(): i32 {
                let mut x: i32 = -1;
                let mut log: i32 = 0;
                _ = run(x, ^mut log);
                return log;
            };
        )") == 66);
    }
}

TEST_CASE("errdefer takes its residual apart with a pattern that fits every value") {
    constexpr std::string_view failing{R"(
        const P = struct { code: i32, line: i32 };
        const R = Result(i32, P);
        const fail = fn(x: i32): R {
            return if (x < 0) R{ .err = P{ .code = 4, .line = 7 } }; else R{ .ok = x };
        };
    )"};
    const auto                 run{[&](std::string_view errdefer) {
        return helpers::compile_and_run(std::string{RESULT_PRELUDE} + std::string{failing} +
                                        "const run = fn(x: i32, log: ^mut i32): R {\n" +
                                        std::string{errdefer} + R"(
                let v = fail(x)?;
                return R{ .ok = v };
            };
            pub const main = fn(): i32 {
                let mut log: i32 = 0;
                _ = run(-1, ^mut log);
                _ = run(1, ^mut log);
                return log;
            };
        )");
    }};

    SECTION("a struct's fields") {
        CHECK(run("errdefer |.{ .code = |c|, .line = |l| }| *log = c * 10 + l;") == 47);
    }

    SECTION("a field by reference") {
        CHECK(run("errdefer |.{ .code = |&c|, .line = _ }| *log = *c;") == 4);
    }

    SECTION("a copy the body may change") {
        CHECK(run("errdefer |mut e| { e.code = e.code + 1; *log = e.code; }") == 5);
    }

    SECTION("a tuple's elements") {
        CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
            const R = Result(i32, struct { i32, i32 });
            const run = fn(log: ^mut i32): R {
                errdefer |.{ |a|, |b| }| *log = a - b;
                return .{ .err = .{ 9, 3 } };
            };
            pub const main = fn(): i32 {
                let mut log: i32 = 0;
                _ = run(^mut log);
                return log;
            };
        )") == 6);
    }

    SECTION("a mutable view is still refused") {
        CHECK(helpers::raised(std::string{RESULT_PRELUDE} + std::string{failing} + R"(
            const run = fn(x: i32): R {
                errdefer |.{ .code = |&mut c|, .line = _ }| c = 0;
                return R{ .ok = fail(x)? };
            };
            pub const main = fn(): i32 { _ = run(1); return 0; };
        )",
                              sema::error::ERRDEFER_MUTABLE_CAPTURE));
    }
}

TEST_CASE("errdefer with Option capturing void") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const O = Option(i32);
        const fail = fn(x: i32): O {
            return if (x < 0) O{ .none = {} }; else O{ .some = x };
        };
        const run = fn(x: i32, log: ^mut i32): O {
            errdefer |e| {
                let check: void = e;
                *log = 42;
            }
            let v = fail(x)?;
            return O{ .some = v };
        };
        pub const main = fn(): i32 {
            let mut x: i32 = -1;
            let mut log: i32 = 0;
            _ = run(x, ^mut log);
            return log;
        };
    )") == 42);
}

TEST_CASE("errdefer runs when a function returns a failure explicitly") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, u8);
        const work = fn(mode: i32, log: ^mut i32): R {
            defer *log = *log * 10 + 1;
            errdefer |e| *log = *log * 10 + @as(i32, e);
            if (mode == 0) { return R{ .err = 7 }; }
            if (mode == 1) { return R{ .ok = 5 }; }
            // Known only at runtime, so `branch` decides
            let r: R = if (mode == 2) .{ .err = 3 } else .{ .ok = 9 };
            return r;
        };
        const run = fn(mode: i32): i32 {
            let mut log: i32 = 0;
            _ = work(mode, ^mut log);
            return log;
        };
        pub const main = fn(): i32 {
            let mut m: i32 = 0;
            m += 0;
            if (run(m) != 71 or run(m + 1) != 1 or run(m + 2) != 31 or run(m + 3) != 1) {
                return 1;
            }
            return 0;
        };
    )") == 0);
}

TEST_CASE("errdefer runs on a returned failure at compile time as at runtime") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, u8);
        const work = fn(mode: i32, log: &mut i32): R {
            defer log = log * 10 + 1;
            errdefer |e| log = log * 10 + @as(i32, e);
            if (mode == 0) { return R{ .err = 7 }; }
            let r: R = if (mode == 2) .{ .err = 3 } else .{ .ok = 9 };
            return r;
        };
        const run = fn(mode: i32): i32 {
            let mut log: i32 = 0;
            _ = work(mode, &mut log);
            return log;
        };
        const folded = [_]i32{ run(0), run(1), run(2) };
        pub const main = fn(): i32 {
            let mut m: i32 = 0;
            m += 0;
            if (folded[0] != run(m) or folded[1] != run(m + 1) or folded[2] != run(m + 2)) {
                return 1;
            }
            return folded[0] + folded[2];
        };
    )") == 71 + 31);
}

TEST_CASE("A returned failure runs only the errdefers still in scope") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, u8);
        const nested = fn(mode: i32, log: ^mut i32): R {
            errdefer *log += 1;
            {
                errdefer *log += 10;
                if (mode == 0) { return R{ .err = 1 }; }
            }
            if (mode == 1) { return R{ .err = 2 }; }
            return R{ .ok = 0 };
        };
        const opt = fn(mode: i32, log: ^mut i32): Option(i32) {
            errdefer *log += 100;
            if (mode == 0) { return .{ .none = {} }; }
            return .{ .some = mode };
        };
        pub const main = fn(): i32 {
            let mut m: i32 = 0;
            m += 0;
            let mut a: i32 = 0;
            let mut b: i32 = 0;
            let mut c: i32 = 0;
            let mut d: i32 = 0;
            let mut e: i32 = 0;
            _ = nested(m, ^mut a);
            _ = nested(m + 1, ^mut b);
            _ = nested(m + 2, ^mut c);
            _ = opt(m, ^mut d);
            _ = opt(m + 1, ^mut e);
            return if (a == 11 and b == 1 and c == 0 and d == 100 and e == 0) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("A return inside a function literal runs none of the enclosing function's defers") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, u8);
        const apply = fn(f: impl Fn(x: i32): i32, v: i32): i32 {
            return f(v);
        };
        const work = fn(log: ^mut i32): R {
            defer *log += 1;
            errdefer *log += 100;
            let doubled = apply(fn(x: i32): i32 {
                if (x > 100) { return 0; }
                return x * 2;
            }, 20);
            if (doubled != 40) { return R{ .err = 1 }; }
            return R{ .ok = doubled };
        };
        pub const main = fn(): i32 {
            let mut log: i32 = 0;
            let r = work(^mut log);
            return if (r == .ok and log == 1) 0 else 1;
        };
    )") == 0);
}

TEST_CASE("errdefer releases what a later move hands on, once on either path") {
    CHECK(helpers::compile_and_run(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        let mut released: i32 = 0;
        let mut kept: i32 = 0;
        @[move_only] const Owner = struct { id: i32 };
        const release = fn(o: Owner): void { released += o.id; };
        const keep = fn(o: Owner): void { kept += o.id; };
        const may = fn(fails: bool): R { if (fails) return .err(1); return .ok(1); };
        const push = fn(fails: bool, o: Owner): R {
            errdefer release(move o);
            let n = may(fails)?;
            keep(move o);
            return .ok(n);
        };
        pub const main = fn(): i32 {
            _ = push(false, .{ .id = 2 });
            _ = push(true, .{ .id = 40 });
            return released + kept;
        };
    )") == 42);
}

TEST_CASE("Fields moved out one at a time are each released once") {
    CHECK(helpers::compile_and_run(R"(
        let mut released: i32 = 0;
        @[move_only] const Owner = struct {
            id: i32,
            pub const finish = fn(self): void { released += self.id; };
        };
        const Ends = struct { a: Owner, b: Owner, n: i32 };
        const keep = fn(o: Owner): void { o.finish(); };
        const VALUE = pick();
        const pick = fn(): i32 {
            let p = .{ 5, 6 };
            return move p.0 + p.1;
        };
        pub const main = fn(): i32 {
            let mut e: Ends = .{ .a = .{ .id = 1 }, .b = .{ .id = 20 }, .n = 3 };
            keep(move e.a);
            e.b.finish();
            return released + e.n + VALUE;
        };
    )") == 35);
}

TEST_CASE("A skipped errdefer releases a value exactly once, at runtime and compile time") {
    constexpr std::string_view source{R"(
        const E = enum {{ bad }};
        const R = builtin.Result(i32, E);
        @[move_only] const Owner = struct {{ log: ^mut i32, by: i32 }};
        const release = fn(o: Owner): void {{ *o.log += o.by; }};
        const keep = fn(o: Owner): void {{ *o.log += o.by * 100; }};
        const may = fn(fails: bool): R {{ if (fails) return .err(.bad); return .ok(1); }};
        const run = fn(first: bool, second: bool, twice: bool, log: ^mut i32): R {{
            let mut o: Owner = .{{ .log = log, .by = 1 }};
            errdefer release(move o);
            _ = may(first)?;
            keep(move o);
            if (twice) {{
                o = .{{ .log = log, .by = 10 }};
                _ = may(second)?;
                keep(move o);
            }}
            _ = may(second)?;
            return .ok(0);
        }};
        const total = fn(): i32 {{
            let mut a: i32 = 0;
            _ = run(true, false, false, ^mut a);
            if (a != 1) return 1;
            a = 0;
            _ = run(false, true, false, ^mut a);
            if (a != 100) return 2;
            a = 0;
            _ = run(false, true, true, ^mut a);
            if (a != 110) return 3;
            a = 0;
            _ = run(false, false, true, ^mut a);
            if (a != 1100) return 4;
            return 0;
        }};
        {}
    )"};
    CHECK(helpers::compile_and_run(
              fmt::format(source, "pub const main = fn(): i32 { return total(); };")) == 0);
    CHECK(helpers::compile_and_run(fmt::format(
              source, "const T = total(); pub const main = fn(): i32 { return T; };")) == 0);
}

} // namespace ghoti::tests
