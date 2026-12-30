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

    SECTION("in a closure, an `async fn` and a method") {
        CHECK(run(R"(
            const S = struct {
                n: i32,
                pub const load = fn(&self): builtin.Result(i32, AppError) { return .ok(read(self.n)?); };
            };
            const later = async fn(n: i32): builtin.Result(i32, AppError) { return .ok(read(n)?); };
            pub const main = fn(): i32 {
                let inner = fn(n: i32): builtin.Result(i32, AppError) { return .ok(find(n)?); };
                let s: S = .{ .n = 0 };
                return shown(inner(1).unwrap_err()) + shown(s.load().unwrap_err());
            };
        )") == 70);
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

TEST_CASE("An error with no way to convert names the impl to write") {
    const auto found{helpers::type_check_diags(std::string{ERRORS} + R"(
        const Other = enum { nope };
        const fails = fn(): builtin.Result(i32, Other) { return .err(.nope); };
        const load = fn(): builtin.Result(i32, AppError) { return .ok(fails()?); };
        pub const main = fn(): i32 { return load().unwrap_or(0); };
    )")};
    CHECK(found.has_code(sema::error::UNWRAP_RETURN_TYPE_MISMATCH));
}

} // namespace ghoti::tests
