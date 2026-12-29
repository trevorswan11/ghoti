#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include "codegen/llvm_scope.hh"
#include "codegen/opt_level.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

// Whether a safe build of `source` can panic with `message`
[[nodiscard]] auto guards(std::string_view source, std::string_view message) -> bool {
    const codegen::llvm_scope scope;
    llvm::LLVMContext         context;
    auto                      ctx{helpers::checked_program(source)};
    const auto                llvm_mod{
        UNWRAP(helpers::emit_llvm_ir(*ctx, context, {.level = target::opt_level::O0}))};
    return helpers::ir_text(*llvm_mod).contains(message);
}

} // namespace

TEST_CASE("A packed struct made of raw bits has its enum and reference fields checked") {
    CHECK(guards(R"(
        const E = enum : u2 { a, b, c };
        const P = packed struct { e: E, n: u6 };
        pub const make = fn(x: u8): P { return @fromBackingInt(P, x); };
    )",
                 "invalid enum value"));
    CHECK(guards(R"(
        const E = enum : u2 { a, b, c };
        const P = packed struct { inner: packed struct { e: E, n: u6 }, tail: u8 };
        pub const make = fn(x: u16): P { return @bitCast(P, x); };
    )",
                 "invalid enum value"));
    CHECK(guards(R"(
        const P = packed struct<'r> { r: &'r u8 };
        pub const make = fn(x: u64): P { return @fromBackingInt(P, x); };
    )",
                 "null reference"));
    // A field that holds every value of its bits needs no check
    CHECK_FALSE(guards(R"(
        const E = enum : u2 { a, b, c, d };
        const P = packed struct { e: E, n: u6 };
        pub const make = fn(x: u8): P { return @fromBackingInt(P, x); };
    )",
                       "invalid enum value"));
}

TEST_CASE("Bits known at compile time that break a packed struct's field are an error") {
    const auto source{GENERATE(as<std::string_view>{},
                               R"(
        const E = enum : u2 { a, b, c };
        const P = packed struct { e: E, n: u6 };
        pub const main = fn(): i32 { let p: P = @fromBackingInt(P, 3); return @intCast(p.n); };
    )",
                               R"(
        const P = packed struct { r: &u8 };
        pub const main = fn(): i32 { let p: P = @fromBackingInt(P, 0); return @intCast(*p.r); };
    )")};
    CHECK(helpers::raised(source, sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::compile_and_run(R"(
        const E = enum : u2 { a, b, c };
        const P = packed struct { e: E, n: u6 };
        pub const main = fn(): i32 {
            let p: P = @fromBackingInt(P, 6);
            return if (p.e == .c) @intCast(p.n) else 9;
        };
    )") == 1);
}

TEST_CASE("A `^` pattern checks its pointer for null in a safe build") {
    constexpr std::string_view PROGRAM{R"(
        const W = struct { pub p: ^i32 };
        pub const read = fn(w: W): i32 {
            return match (w) {
                .{ .p = ^8 } => 1,
                .{ .p = ^|v| } => v,
            };
        };
    )"};
    CHECK(guards(PROGRAM, "dereference of null pointer"));
    // An arm for `nullptr` ahead of it still matches a null pointer
    CHECK(helpers::compile_and_run(R"(
        const W = struct { pub p: ^i32 };
        const read = fn(w: W): i32 {
            return match (w) {
                .{ .p = nullptr } => 0,
                .{ .p = ^8 } => 1,
                .{ .p = ^|v| } => v,
            };
        };
        pub const main = fn(): i32 {
            let v: i32 = 8;
            let u: i32 = 40;
            return read(W{ .p = ^v }) + read(W{ .p = nullptr }) + read(W{ .p = ^u }) + 1;
        };
    )") == 42);
}

TEST_CASE("A slice's pointer can't be assigned null") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let mut a = [2]u8{ 1, 2 };
            let mut s: []mut u8 = a[..];
            s.ptr = nullptr;
            return @intCast(s.len);
        };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(guards(R"(
        pub const set = fn(s: &mut []mut u8, p: ^mut u8): void { s.ptr = p; };
    )",
                 "dereference of null pointer"));
    CHECK(helpers::compile_and_run(R"(
        const set = fn(s: &mut []mut u8, p: ^mut u8): void { s.ptr = p; };
        pub const main = fn(): i32 {
            let mut a = [2]u8{ 1, 2 };
            let mut s: []mut u8 = a[..];
            set(&mut s, ^mut a[1]);
            s.len = 1;
            return @intCast(s[0]);
        };
    )") == 2);
}

TEST_CASE("A sentinel needs all zero bits to be a value of its element type") {
    const auto element{GENERATE(as<std::string_view>{},
                                "enum { a = 1, b }",
                                "[]u8",
                                "struct { r: []u8 }",
                                "struct { @[excludes(0)] n: u8 }",
                                "fn(): void",
                                "[2]enum { a = 1, b }")};
    CAPTURE(element);
    CHECK(helpers::raised(
        fmt::format("const T = {}; const S = [:0]T; pub const n = @sizeOf(S);", element),
        sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(
        fmt::format("const T = {}; const A = [2:0]T; pub const n = @sizeOf(A);", element),
        sema::error::TYPE_MISMATCH));
}

TEST_CASE("A sentinel is allowed wherever zero is a value, a niche's included") {
    CHECK(helpers::compile_and_run(R"(
        const E = enum { zero, one };
        const Opt = builtin.Option(&u8);
        pub const main = fn(): i32 {
            let e: [2:0]E = .{ .one, .one };
            let b: [1:0]bool = .{ true };
            let o: [1:0]Opt = .{ .none };
            let p: [1:0]^u8 = .{ nullptr };
            let s: [1:0]struct { a: u8, b: bool } = .{ .{ .a = 1, .b = true } };
            if (e[2] != .zero or b[1] or o[1].is_some() or p[1] or s[1].a != 0) return 1;
            return @intCast(e.len + b.len + o.len + p.len + s.len) - 6;
        };
    )") == 0);
}

} // namespace ghoti::tests
