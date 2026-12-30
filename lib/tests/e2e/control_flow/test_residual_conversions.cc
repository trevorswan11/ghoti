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

constexpr std::string_view ERRORS{R"(
const IoError = enum { denied, gone };
const Missing = struct { what: i32 };
const AppError = union(enum) { io: IoError, missing: i32 };
let mut calls: i32 = 0;
impl builtin.From(IoError) for AppError {
    pub const from = fn(e: IoError): AppError { calls += 1; return .{ .io = e }; };
}
impl builtin.From(Missing) for AppError {
    pub const from = fn(m: Missing): AppError { return .{ .missing = m.what }; };
}
const read = fn(n: i32): builtin.Result(i32, IoError) {
    if (n == 0) { return .err(.gone); }
    return .ok(n);
};
const find = fn(n: i32): builtin.Result(i32, Missing) {
    if (n == 1) { return .err(.{ .what = 40 }); }
    return .ok(n * 2);
};
const shown = fn(e: AppError): i32 {
    return match (e) { .io(|io|) => if (io == .gone) 30 else 31, .missing(|n|) => n };
};
)"};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(std::string{ERRORS} + std::string{body});
}

} // namespace

TEST_CASE("`?` converts an error with the `From` of the error it returns (#1709)") {
    CHECK(run(R"(
        const load = fn(n: i32): builtin.Result(i32, AppError) { return .ok(find(read(n)?)?); };
        const code = fn(n: i32): i32 {
            return match (load(n)) { .ok(|v|) => v, .err(|e|) => shown(e) };
        };
        pub const main = fn(): i32 { return code(0) + code(1) + code(3); };
    )") == 30 + 40 + 6);

    SECTION("in a closure and a method") {
        CHECK(run(R"(
            const S = struct {
                n: i32,
                pub const load = fn(&self): builtin.Result(i32, AppError) { return .ok(read(self.n)?); };
            };
            pub const main = fn(): i32 {
                let inner = fn(n: i32): builtin.Result(i32, AppError) { return .ok(find(n)?); };
                let s: S = .{ .n = 0 };
                return shown(inner(1).unwrap_err()) + shown(s.load().unwrap_err());
            };
        )") == 70);
    }

    SECTION("in an `async fn`, once what it waits for is ready") {
        CHECK(run(R"(
            const nothing = fn(_: ^mut opaque, _: usize): void {};
            const Once = struct {
                asked: bool = false,
                pub const poll = fn(&mut self, _: &mut builtin.Context): builtin.Poll(i32) {
                    if (self.asked) return .{ .ready = 0 };
                    self.asked = true;
                    return .pending;
                };
                pub const poll_cancel = fn(&mut self, _: &mut builtin.Context): builtin.Poll(builtin.Option(i32)) {
                    self.asked = true;
                    return .{ .ready = .none };
                };
            };
            impl builtin.Future for Once { const Output = i32; }
            const once = fn(): Once { return .{}; };
            const later = async fn(): builtin.Result(i32, AppError) { return .ok(read(once().await)?); };
            pub const main = fn(): i32 {
                let mut unused = false;
                let mut cx: builtin.Context = .{
                    .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut unused), .wake_fn = nothing },
                };
                let mut running = later();
                let mut polls: i32 = 0;
                loop {
                    polls += 1;
                    match (running.poll(&mut cx)) {
                        .ready(|out|) => return shown(out.unwrap_err()) + polls * 100 + calls * 5,
                        .pending => {},
                    }
                }
            };
        )") == 30 + 2 * 100 + 5);
    }

    SECTION("at compile time") {
        CHECK(run(R"(
            const Quiet = struct { n: i32 };
            impl builtin.From(IoError) for Quiet { pub const from = fn(e: IoError): Quiet { return .{ .n = if (e == .gone) 7 else 8 }; }; }
            const load = fn(n: i32): builtin.Result(i32, Quiet) { return .ok(read(n)?); };
            const BAD = load(0).unwrap_err().n;
            pub const main = fn(): i32 { return BAD; };
        )") == 7);
    }
}

TEST_CASE("An error that converts on its own runs no `From`") {
    CHECK(run(R"(
        const Wider = IoError || enum { other };
        const same = fn(): builtin.Result(i32, IoError) { return .ok(read(0)?); };
        const wider = fn(): builtin.Result(i32, Wider) { return .ok(read(0)?); };
        const made = fn(): builtin.Result(i32, AppError) { return .ok(read(0)?); };
        pub const main = fn(): i32 {
            _ = same();
            _ = wider();
            let before = calls;
            _ = made();
            return before * 10 + calls;
        };
    )") == 1);
}

TEST_CASE("A `From` for `void` lets `?` on an `Option` return an error") {
    CHECK(run(R"(
        impl builtin.From(void) for AppError { pub const from = fn(nothing: void): AppError { _ = nothing; return .{ .missing = 9 }; }; }
        const none = fn(): builtin.Option(i32) { return .none; };
        const load = fn(): builtin.Result(i32, AppError) { return .ok(none()?); };
        pub const main = fn(): i32 { return shown(load().unwrap_err()); };
    )") == 9);
}

TEST_CASE("A move-only error is handed to its `From` once") {
    CHECK(run(R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const Outer = struct { held: Held };
        impl builtin.From(Held) for Outer { pub const from = fn(h: Held): Outer { return .{ .held = move h }; }; }
        const fails = fn(): builtin.Result(i32, Held) { return .err(.{ .v = 5 }); };
        const load = fn(): builtin.Result(i32, Outer) { return .ok(fails()?); };
        pub const main = fn(): i32 { { let r = load(); _ = &r; } return dropped; };
    )") == 5);
}

TEST_CASE("`?` leaves an error with something to drop to whoever it is returned to") {
    constexpr std::string_view held{R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const fails = fn(): builtin.Result(i32, Held) { return .err(.{ .v = 5 }); };
        const works = fn(): builtin.Result(i32, Held) { return .ok(1); };
        const both = fn(): builtin.Result(Held, Held) { return .err(.{ .v = 5 }); };
    )"};
    const std::string_view     body{GENERATE("return .ok(fails()?);",
                                             "let n = fails()?; return .ok(n);",
                                             "let r = fails(); return .ok((move r)?);",
                                             "return .ok((both()?).v);",
                                             "return .ok(works()? + fails()?);")};
    CAPTURE(body);
    CHECK(run(std::string{held} +
              fmt::format("const load = fn(): builtin.Result(i32, Held) {{ {} }}; pub const main = "
                          "fn(): i32 {{ {{ let r = load(); _ = &r; }} return dropped; }};",
                          body)) == 5);
}

TEST_CASE("`?` converts through a `From` written for every enum") {
    constexpr std::string_view any{R"(
        const Code = struct { v: i32 };
        impl(E: type) builtin.From(E) for Code where (@typeInfo(E) == .enum) {
            pub const from = fn(e: E): Code { return .{ .v = @backingInt(e) }; };
        }
        impl builtin.ExitCode for Code { pub const to_exit_code = fn(&self): i32 { return self.v; }; }
        const Low = enum { a, b };
        const High = enum { c = 7 };
        const low = fn(): builtin.Result(i32, Low) { return .err(.b); };
        const high = fn(): builtin.Result(i32, High) { return .err(.c); };
        const each = fn(first: bool): builtin.Result(i32, Code) {
            if (first) { return .ok(low()?); }
            return .ok(high()?);
        };
    )"};
    CHECK(run(std::string{any} + R"(
        pub const main = fn(): i32 {
            return each(true).unwrap_err().v * 10 + each(false).unwrap_err().v;
        };
    )") == 17);
    CHECK(run(std::string{any} +
              "pub const main = fn(): builtin.Result(i32, Code) { return .ok(high()?); };") == 7);
    CHECK(helpers::raised(std::string{any} + R"(
        const number = fn(): builtin.Result(i32, i32) { return .err(3); };
        const load = fn(): builtin.Result(i32, Code) { return .ok(number()?); };
        pub const main = fn(): i32 { return load().unwrap_or(0); };
    )",
                          sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
}

TEST_CASE("`?` leaves what a type of its own keeps to be dropped") {
    CHECK(run(R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const Custom = struct { n: i32, held: Held };
        impl builtin.Unwrappable for Custom {
            const Output = i32;
            const Residual = Held;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, Held) {
                if (self.n < 0) return .{ .@"break" = .{ .v = 7 } };
                return .{ .@"continue" = &mut? self.n };
            };
        }
        const make = fn(n: i32): Custom { return .{ .n = n, .held = .{ .v = 5 } }; };
        const load = fn(n: i32): builtin.Result(i32, Held) { return .ok(make(n)?); };
        pub const main = fn(): i32 {
            { let r = load(3); _ = &r; }
            let kept = dropped;
            { let r = load(-1); _ = &r; }
            return kept * 10 + dropped;
        };
    )") == 5 * 10 + 5 + 5 + 7);
}

TEST_CASE("A test that `?` fails still drops the error it found") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const fails = fn(): builtin.Result(i32, Held) { return .err(.{ .v = 23 }); };
        test "drops" { _ = fails()?; }
        pub const test_runner = fn(_: [][:0]u8, tests: []builtin.Test): i32 {
            let mut passed: i32 = 0;
            for (tests) |entry| { if (entry.func()) { passed += 1; } }
            return dropped + passed;
        };
    )") == 23);
}

TEST_CASE("`?` on a conversion that can't fail gives what it made") {
    CHECK(run(R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const Failed = enum { no };
        const same = fn(n: u8): builtin.Result(u32, noreturn) { return .ok(u32.try_from(n)? + 1); };
        const other = fn(n: u8): builtin.Result(u32, Failed) {
            let held: Held = .{ .v = 1 };
            let wide = u32.try_from(n)?;
            _ = &held;
            return .ok(wide + 1);
        };
        const each = fn(comptime T: type, n: u8): builtin.Result(T, Failed) where T: builtin.From(u8) {
            return .ok(T.try_from(n)?);
        };
        const KNOWN = same(4).unwrap();
        pub const main = fn(): i32 {
            let sum = same(1).unwrap() + other(2).unwrap_or(0) + each(u32, 3).unwrap_or(0) + KNOWN;
            return @intCast(i32, sum) * 10 + dropped;
        };
    )") == 131);
}

TEST_CASE("An error with no way to convert names the impl to write") {
    const auto found{helpers::type_check_diags(std::string{ERRORS} + R"(
        const Other = enum { nope };
        const fails = fn(): builtin.Result(i32, Other) { return .err(.nope); };
        const load = fn(): builtin.Result(i32, AppError) { return .ok(fails()?); };
        pub const main = fn(): i32 { return load().unwrap_or(0); };
    )")};
    CHECK(found.has_code(sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
}

TEST_CASE("`?` gives back no error that borrows from the function it leaves") {
    const auto [error, convert]{GENERATE(table<std::string_view, std::string_view>({
        {"Low", ""},
        {"High",
         "impl<'a> builtin.From(Low<'a>) for High<'a> { pub const from = fn(l: Low<'a>): High<'a> "
         "{ return .{ .s = l.s }; }; }"},
    }))};
    CAPTURE(error);
    const auto program{[&](std::string_view given) {
        return fmt::format(R"(
            const Low = struct<'r> {{ s: []'r u8 }};
            const High = struct<'r> {{ s: []'r u8 }};
            {}
            const low = fn<'a>(s: []'a u8): builtin.Result(i32, Low<'a>) {{ return .err(.{{ .s = s }}); }};
            const go = fn<'b>(x: []'b u8): builtin.Result(i32, {}<'b>) {{
                let mut own: [2]u8 = .{{ 1, 2 }};
                own[0] = x[0];
                return .ok(low({})?);
            }};
            pub const main = fn(): i32 {{ return match (go("a")) {{ .ok(|n|) => n, .err(|e|) => e.s[0] }}; }};
        )",
                           convert,
                           error,
                           given);
    }};
    CHECK(helpers::raised(program("own[0..]"), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(program("x")) == 'a');
}

TEST_CASE("`?` lets an error leave that copied what it was made from") {
    CHECK(helpers::compile_and_run(R"(
        const Low = struct<'r> { s: []'r u8 };
        const Own = struct<'m> { first: u8, note: []'m u8 };
        impl<'a, 'b> builtin.From(Low<'a>) for Own<'b> {
            pub const from = fn(l: Low<'a>): Own<'b> { return .{ .first = l.s[0], .note = "copied" }; };
        }
        const low = fn<'a>(s: []'a u8): builtin.Result(i32, Low<'a>) { return .err(.{ .s = s }); };
        const go = fn(): builtin.Result(i32, Own) { let b = [_]u8{ 7, 2 }; return .ok(low(b[..])?); };
        pub const main = fn(): i32 {
            return match (go()) { .ok(|_|) => 0, .err(|e|) => e.first + @intCast(i32, e.note.len) };
        };
    )") == 13);
}

TEST_CASE("`?` keeps what a success borrows apart from what the failure does") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn<'s, 'e>(s: []'s u8, e: []'e u8): builtin.Result([]'s u8, []'e u8) {
            _ = e;
            return .ok(s);
        };
        const go = fn<'e>(e: []'e u8): builtin.Result(i32, []'e u8) {
            let own = [_]u8{ 7, 8 };
            let got = pick(own[..], e)?;
            return .ok(got[0]);
        };
        pub const main = fn(): i32 { return match (go("a")) { .ok(|n|) => n, .err(|_|) => 0 }; };
    )") == 7);
}

} // namespace ghoti::tests
