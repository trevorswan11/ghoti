#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>

#include "compiler/module/memory_loader.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

using sema::error;

[[nodiscard]] auto built_source(std::string_view text) -> helpers::uir_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

// A small optional and result, each unwrappable and rewrappable
constexpr std::string_view TYPES{R"(
    const Opt = union(enum) {
        some: i32,
        none: void,
    };

    impl builtin.Unwrappable for Opt {
        const Output = i32;
        const Residual = void;
        pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, void) {
            return match (self) {
                .some => |&mut? v| .{ .continue = v },
                .none => .{ .break = {} },
            };
        };
    }

    impl builtin.Rewrappable for Opt {
        const From = void;
        pub const from_residual = fn(_: void): @This() {
            return .{ .none = {} };
        };
    }

    const Res = union(enum) {
        ok: i32,
        err: u8,
    };

    impl builtin.Unwrappable for Res {
        const Output = i32;
        const Residual = u8;
        pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {
            return match (self) {
                .ok => |&mut? v| .{ .continue = v },
                .err => |e| .{ .break = e },
            };
        };
    }

    impl builtin.Rewrappable for Res {
        const From = u8;
        pub const from_residual = fn(e: u8): @This() {
            return .{ .err = e };
        };
    }
)"};

[[nodiscard]] auto with_types(std::string_view body) -> std::string {
    return std::string{TYPES} + std::string{body};
}

} // namespace

TEST_CASE("A match through a reference captures by reference", "[uir]") {
    const auto outcome{built_source(R"(
        const U = union(enum) { a: i32, b: void };
        pub const bump = fn(u: &mut U): void {
            match (u) {
                .a => |&mut v| { v += 1; },
                .b => {},
            }
        };
        pub const read = fn(u: &U): i32 {
            return match (u) {
                .a => |&v| v,
                .b => 0,
            };
        };
    )")};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("A mutable capture of an immutable value is rejected", "[uir]") {
    const auto run{helpers::uir_rejected(R"(
        const U = union(enum) { a: i32, b: void };
        pub const f = fn(u: &U): void {
            match (u) {
                .a => |&mut v| { v += 1; },
                .b => {},
            }
        };
    )")};
    CHECK(run.codes() == std::vector{error::ASSIGNMENT_TO_CONST});
    CHECK(run.messages().front() == "Cannot capture an immutable value by mutable reference");
}

TEST_CASE("`?` and `!` lower to branch, a tag test and the residual path", "[uir]") {
    const auto outcome{built_source(with_types(R"(
        pub const plus_one = fn(o: Opt): Opt {
            let v = o?;
            return .{ .some = v + 1 };
        };
        pub const force = fn(o: Opt): i32 { return o!; };
        pub const checked = fn(r: Res): Res {
            let v = r?;
            return .{ .ok = v * 2 };
        };
        pub const force_res = fn(r: Res): i32 { return r!; };
    )"))};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("`?` runs the defers above it before returning", "[uir]") {
    const auto outcome{built_source(with_types(R"(
        pub let mut count: i32 = 0;
        pub const f = fn(r: Res): Res {
            defer count += 1;
            let v = r?;
            return .{ .ok = v };
        };
    )"))};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("An unwrapping `if` captures the payload and the residual", "[uir]") {
    const auto outcome{built_source(with_types(R"(
        pub const value_or = fn(o: Opt, fallback: i32): i32 {
            if (o) |v| { return v; }
            return fallback;
        };
        pub const code = fn(r: Res): i32 {
            if (r) |v| { return v + 1; } else |e| { return @intCast(e); }
        };
        pub const bump = fn(r: &mut Res): void {
            if (r) |&mut v| { v += 1; }
        };
    )"))};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("An unwrapping `while` runs branch on every iteration", "[uir]") {
    const auto outcome{built_source(with_types(R"(
        const Counter = struct { left: i32 };
        const next = fn(c: &mut Counter): Res {
            if (c.left == 0) { return .{ .err = 7 }; }
            c.left -= 1;
            return .{ .ok = c.left };
        };
        pub const total = fn(n: i32): i32 {
            let mut c: Counter = .{ .left = n };
            let mut sum: i32 = 0;
            while (next(&mut c)) |v| : (sum += v) {
                sum += 1;
            } else |e| {
                sum += @intCast(e);
            }
            return sum;
        };
    )"))};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("A reference a method returns is read before the other operand", "[uir]") {
    const auto outcome{built_source(R"(
        const P = struct { a: i32, pub const get = fn(&self): &i32 { return &self.a; }; };
        const g = fn(): i32 { return 3; };
        pub const main = fn(): i32 { let p: P = .{ .a = 2 }; return p.get() + g(); };
    )")};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("An `else` capture of a residual that carries nothing is reported", "[uir]") {
    const auto run{helpers::uir_rejected(with_types(R"(
        pub const f = fn(o: Opt): i32 {
            return if (o) |v| v else |e| 0;
        };
    )"))};
    CHECK(run.codes() == std::vector{error::ILLEGAL_UNWRAP_CAPTURE});
    CHECK(run.messages().front() ==
          "'Opt' carries nothing when it doesn't unwrap, so its `else` has no value to capture");
}

TEST_CASE("`?` on a type that isn't unwrappable is reported", "[uir]") {
    const auto run{helpers::uir_rejected(R"(
        const U = union(enum) { a: i32, b: void };
        pub const f = fn(u: U): i32 { return u!; };
    )")};
    CHECK(run.codes() == std::vector{error::UNWRAP_ON_NON_RESULT});
    CHECK(run.messages().front() ==
          "the postfix '!' operator expects a type implementing 'builtin.Unwrappable'; 'U' does "
          "not implement it; add 'impl builtin.Unwrappable for U'");
}

TEST_CASE("`?` in a function whose return type can't take the residual is reported", "[uir]") {
    const auto run{helpers::uir_rejected(with_types(R"(
        pub const f = fn(o: Opt): i32 {
            let v = o?;
            return v;
        };
    )"))};
    CHECK(run.codes() == std::vector{error::UNWRAP_RETURN_TYPE_MISMATCH});
    CHECK(run.messages().front() ==
          "the '?' operator propagates a 'Opt' residual ('void') but 'i32' does not implement "
          "'builtin.Rewrappable'");
}

TEST_CASE("A `dyn` of an interface with a defaulted associated type", "[uir]") {
    const auto outcome{built_source(R"(
        const Sink = interface {
            Error: type = u8;
            pub const put = fn(&mut self, b: u8): i32;
            pub const code = fn(&mut self, e: Error): i32 { return self.put(e) + 1; };
        };
        const Count = struct { n: i32 };
        impl Sink for Count {
            pub const put = fn(&mut self, b: u8): i32 {
                self.n += 1;
                return @intCast(b);
            };
        }
        const twice = fn(s: &mut dyn Sink): i32 { return s.code(3) + s.put(4); };
        pub const main = fn(): i32 {
            let mut c: Count = .{ .n = 0 };
            return twice(&mut c) + c.n;
        };
    )")};
    INFO(outcome.detail);
    // The old GIR types the default method's `e: Error` as `type`, a recorded legacy bug
    CHECK(outcome.built);
}

TEST_CASE("A `dyn` names its associated types' defaults", "[uir]") {
    const auto outcome{built_source(R"(
        const Sink = interface {
            Error: type = u8;
            pub const put = fn(&mut self, b: u8): i32;
            pub const twice = fn(&mut self, b: u8): i32 { return self.put(b) + self.put(b); };
        };
        const Count = struct { n: i32 };
        impl Sink for Count {
            pub const put = fn(&mut self, b: u8): i32 {
                self.n += 1;
                return @intCast(b);
            };
        }
        const run = fn(s: &mut dyn Sink): i32 { return s.twice(3); };
        pub const main = fn(): i32 {
            let mut c: Count = .{ .n = 0 };
            return run(&mut c) + c.n;
        };
    )")};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("A match on a call's aggregate result takes it apart in a copy", "[uir]") {
    const auto outcome{built_source(with_types(R"(
        const make = fn(x: i32): Res { if (x < 0) { return .{ .err = 1 }; } return .{ .ok = x }; };
        pub const code = fn(x: i32): i32 {
            return match (make(x)) {
                .ok => |v| v,
                .err => x - 1,
            };
        };
    )"))};
    INFO(outcome.detail);
    CHECK(outcome.built);
}

TEST_CASE("Unwrapping `if`, `while`, `?` and errdefer run at compile time", "[uir]") {
    const auto run{helpers::uir_accepted(with_types(R"(
        const pick = fn(o: Opt): i32 { if (o) |v| { return v; } else { return -1; } };
        const code = fn(r: Res): i32 { return if (r) |v| v else |e| @as(i32, e) + 100; };
        const Counter = struct { left: i32 };
        const next = fn(c: &mut Counter): Res {
            if (c.left == 0) { return .{ .err = 7 }; }
            c.left -= 1;
            return .{ .ok = c.left };
        };
        const total = fn(n: i32): i32 {
            let mut c: Counter = .{ .left = n };
            let mut sum: i32 = 0;
            while (next(&mut c)) |v| { sum += v; } else |e| { sum += @as(i32, e) * 10; }
            return sum;
        };
        const plus = fn(o: Opt): Opt {
            let v = o?;
            return .{ .some = v + 1 };
        };
        const or_zero = fn(o: Opt): i32 { return if (o) |v| v else 0; };
        const bump = fn(): i32 {
            let mut o: Opt = .{ .some = 1 };
            if (o) |&mut v| { v += 4; }
            return or_zero(o);
        };
        const logged = fn(r: Res, log: &mut i32): Res {
            defer log += 1;
            errdefer log += 100;
            let v = r?;
            return .{ .ok = v };
        };
        const run_log = fn(r: Res): i32 {
            let mut log: i32 = 0;
            _ = logged(r, &mut log);
            return log;
        };
        const some = pick(.{ .some = 5 });
        const none = pick(.{ .none = {} });
        const residual = code(.{ .err = 3 });
        const looped = total(3);
        const propagated = or_zero(plus(.{ .some = 1 }));
        const stopped = or_zero(plus(.{ .none = {} }));
        const written = bump();
        const failed = run_log(.{ .err = 1 });
        const passed = run_log(.{ .ok = 1 });
    )"))};
    CHECK(run.int_value("some") == 5);
    CHECK(run.int_value("none") == -1);
    CHECK(run.int_value("residual") == 103);
    CHECK(run.int_value("looped") == 73);
    CHECK(run.int_value("propagated") == 2);
    CHECK(run.int_value("stopped") == 0);
    CHECK(run.int_value("written") == 5);
    CHECK(run.int_value("failed") == 101);
    CHECK(run.int_value("passed") == 1);
}

TEST_CASE("A `!` that fails at compile time is reported", "[uir]") {
    const auto run{helpers::uir_rejected(with_types(R"(
        const get = fn(o: Opt): i32 { return o!; };
        const unwrapped = get(.{ .none = {} });
    )"))};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK(run.messages().front() == "'!' unwrapped an empty optional");
}

namespace {

constexpr std::string_view RESULT_PRELUDE = R"(
const Result = fn(comptime T: type, comptime E: type): type { return union(enum) { ok: T, err: E }; };
impl(T: type, E: type) builtin.Unwrappable for Result(T, E) {
    const Output = T;
    const Residual = E;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? T, E) {
        return match (self) {
            .ok => |&mut? v| .{ .@"continue" = v },
            .err => |e| .{ .@"break" = e },
        };
    };
}
impl(T: type, E: type) builtin.Rewrappable for Result(T, E) {
    const From = E;
    pub const from_residual = fn(r: E): @This() { return .{ .err = r }; };
}
const Option = fn(comptime T: type): type { return union(enum) { some: T, none: void }; };
impl(T: type) builtin.Unwrappable for Option(T) {
    const Output = T;
    const Residual = void;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? T, void) {
        return match (self) {
            .some => |&mut? v| .{ .@"continue" = v },
            .none => .{ .@"break" = {} },
        };
    };
}
impl(T: type) builtin.Rewrappable for Option(T) {
    const From = void;
    pub const from_residual = fn(_: void): @This() { return .{ .none = {} }; };
}
)";

} // namespace

TEST_CASE("`?` type-checks the lowered Result propagation") {
    SECTION("Matching error payloads pass the type check") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
const R = Result(i32, i32);
const inner = fn(): R { return R{ .ok = 1 }; };
const outer = fn(): R {
    let v = inner()?;
    return R{ .ok = v };
};
)");
    }
}

TEST_CASE("Resolving well-formed `?` propagation") {
    SECTION("`?` yields the `ok` payload, enclosing function returns a matching Result") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const g = fn(): R { return R{ .ok = 1 }; };
        const f = fn(): R { let v = g()?; return R{ .ok = v }; };
    )");
    }

    SECTION("`?` yields the `some` payload, enclosing function returns a matching Optional") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
        const O = Option(i32);
        const g = fn(): O { return O{ .some = 1 }; };
        const f = fn(): O { let v = g()?; return O{ .some = v }; };
    )");
    }

    SECTION("Structurally valid: same family, and the two `ok` payload types need not match") {
        helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
        const In = Result(i32, i32);
        const Out = Result(bool, i32);
        const inner = fn(): In { return In{ .ok = 1 }; };
        const outer = fn(): Out { let v = inner()?; _ = v; return Out{ .ok = true }; };
    )");
    }
}

TEST_CASE("Resolving well-formed `!` assert-unwrap") {
    helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, bool);
        const f = fn(r: R): i32 { return r!; };
    )");

    helpers::expect_accepted(std::string{RESULT_PRELUDE} + R"(
        const O = Option(i32);
        const f = fn(o: O): i32 { return o!; };
    )");
}

TEST_CASE("`?` / `!` on a non-Result operand is rejected") {
    helpers::expect_diagnostics(
        "const f = fn(x: i32): i32 { x?; };",
        sema::diagnostic{
            "the postfix '?' operator expects a type implementing 'builtin.Unwrappable'; "
            "'i32' does not implement it",
            sema::error::UNWRAP_ON_NON_RESULT,
            std::pair{0UZ, 28UZ}});

    helpers::expect_diagnostics(
        "const f = fn(x: i32): i32 { x!; };",
        sema::diagnostic{
            "the postfix '!' operator expects a type implementing 'builtin.Unwrappable'; "
            "'i32' does not implement it",
            sema::error::UNWRAP_ON_NON_RESULT,
            std::pair{0UZ, 28UZ}});

    helpers::expect_diagnostics(
        R"(
const U = union(enum) { a: i32, b: i32 };
const f = fn(u: U): i32 { return u!; };
)",
        sema::diagnostic{
            "the postfix '!' operator expects a type implementing 'builtin.Unwrappable'; "
            "'U' does not implement it; add 'impl builtin.Unwrappable for U'",
            sema::error::UNWRAP_ON_NON_RESULT,
            std::pair{2UZ, 33UZ}});
}

TEST_CASE("`?` outside a function is rejected") {
    helpers::expect_diagnostics(
        std::string{RESULT_PRELUDE} + R"(
const R = Result(i32, i32);
const res = R{ .ok = 1 };
const b = res?;
)",
        sema::diagnostic{"the '?' operator can only be used inside a function",
                         sema::error::UNWRAP_OUTSIDE_FUNCTION,
                         std::pair{34UZ, 10UZ}});
}

TEST_CASE("`?` requires the enclosing function to return a matching Result / Optional") {
    SECTION("Enclosing function does not implement Rewrappable") {
        helpers::expect_diagnostics(
            std::string{RESULT_PRELUDE} + R"(
const R = Result(i32, i32);
const f = fn(r: R): i32 {
    return r?;
};
)",
            sema::diagnostic{
                "the '?' operator propagates a 'Result(i32, i32)' residual ('i32') but 'i32' "
                "does not implement 'builtin.Rewrappable'",
                sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                std::pair{34UZ, 11UZ}});
    }

    SECTION("Optional `?` inside a Result-returning function: From mismatch") {
        helpers::expect_diagnostics(
            std::string{RESULT_PRELUDE} + R"(
const O = Option(i32);
const R = Result(i32, i32);
const f = fn(o: O): R {
    return o?;
};
)",
            sema::diagnostic{"the '?' operator propagates a 'Option(i32)' residual ('void') but "
                             "'Result(i32, i32)' is not rebuildable from 'void'; implement "
                             "'builtin.Rewrappable for Result(i32, i32)' with From = 'void'",
                             sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                             std::pair{35UZ, 11UZ}});
    }
}

TEST_CASE("Nominal Unwrappable and Rewrappable resolution") {
    SECTION("Custom union implementing Unwrappable and Rewrappable") {
        helpers::expect_accepted(R"(
        const MyRes = union(enum) { val: i32, fail: u8 };
        impl builtin.Unwrappable for MyRes {
            const Output = i32;
            const Residual = u8;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {
                return match (self) {
                    .val => |&mut? v| .{ .@"continue" = v },
                    .fail => |code| .{ .@"break" = code },
                };
            };
        }
        impl builtin.Rewrappable for MyRes {
            const From = u8;
            pub const from_residual = fn(r: u8): @This() { return MyRes{ .fail = r }; };
        }
        const f = fn(m: MyRes): MyRes {
            let v = m?;
            return MyRes{ .val = v };
        };
        const g = fn(m: MyRes): i32 {
            return m!;
        };
        )");
    }

    SECTION("Cross-function widening of residual") {
        helpers::expect_accepted(R"(
        const MyRes = union(enum) { val: i32, fail: u8 };
        impl builtin.Unwrappable for MyRes {
            const Output = i32;
            const Residual = u8;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {
                return match (self) {
                    .val => |&mut? v| .{ .@"continue" = v },
                    .fail => |code| .{ .@"break" = code },
                };
            };
        }
        const BigRes = union(enum) { val: i32, fail: u32 };
        impl builtin.Rewrappable for BigRes {
            const From = u32;
            pub const from_residual = fn(r: u32): @This() { return BigRes{ .fail = r }; };
        }
        const f = fn(m: MyRes): BigRes {
            let v = m?;
            return BigRes{ .val = v };
        };
        )");
    }

    SECTION("Narrowing residual is rejected with cast rejection reason") {
        helpers::expect_diagnostics(
            R"(
const BigRes = union(enum) { val: i32, fail: u32 };
impl builtin.Unwrappable for BigRes {
    const Output = i32;
    const Residual = u32;
    pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u32) {
        return match (self) {
            .val => |&mut? v| .{ .@"continue" = v },
            .fail => |f| .{ .@"break" = f },
        };
    };
}
const SmallRes = union(enum) { val: i32, fail: u8 };
impl builtin.Rewrappable for SmallRes {
    const From = u8;
    pub const from_residual = fn(r: u8): @This() { return SmallRes{ .fail = r }; };
}
const g = fn(m: BigRes): SmallRes {
    return m?;
};
)",
            sema::diagnostic{
                "the '?' operator propagates a 'BigRes' residual ('u32') but 'SmallRes' is not "
                "rebuildable from 'u32' (narrowing conversion from 'u32' to 'u8' may truncate high "
                "bits; "
                "use @intCast for a checked conversion or @truncate to discard high bits); "
                "implement 'builtin.Rewrappable for SmallRes' with From = 'u32'",
                sema::error::UNWRAP_RETURN_TYPE_MISMATCH,
                std::pair{18UZ, 11UZ}});
    }
}

TEST_CASE("GIR `?` branches on the discriminant and emits a divergent return") {
    // `inner(x)` depends on a parameter, so the `?` cannot be constant-folded away.
    auto ctx{helpers::checked_program(std::string{RESULT_PRELUDE} + R"(
        const R = Result(i32, i32);
        const inner = fn(x: i32): R {
            return if (x > 0) R{ .ok = x }; else R{ .err = 1 };
        };
        const outer = fn(x: i32): R {
            let v = inner(x)?;
            return R{ .ok = v + 1 };
        };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "outer")};
    CHECK(dump_text.find("cond_goto") != std::string::npos);
    CHECK(dump_text.find("ret") != dump_text.rfind("ret"));
}

TEST_CASE("GIR `!` guards the discriminant with a panic_handler call") {
    auto ctx{helpers::checked_program(std::string{RESULT_PRELUDE} + R"(
        const O = Option(i32);
        const grab = fn(o: O): i32 { return o!; };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "grab")};
    CHECK(dump_text.find("cond_goto") != std::string::npos);
    CHECK(dump_text.find("panic_handler") != std::string::npos);
}

TEST_CASE("GIR reading a tagged-union field is discriminant-guarded") {
    auto ctx{helpers::checked_program(R"(
        const U = union(enum) { a: i32, b: i32 };
        const read_a = fn(u: U): i32 { return u.a; };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "read_a")};
    CHECK(dump_text.find("cond_goto") != std::string::npos);
    CHECK(dump_text.find("panic_handler") != std::string::npos);
}

} // namespace ghoti::tests
