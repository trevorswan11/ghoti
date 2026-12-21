#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// In memory: `make` by ghoti's convention, `make_c` by the Windows C ABI; `small_c` in registers
constexpr std::string_view PROGRAM{R"(
    const P = struct { a: [8]i64, b: i64 };
    const S24 = extern struct { a: i64, b: i64, c: i64 };
    const S8 = extern struct { a: i32, b: i32 };
    pub const make = fn(x: i64): P { return .{ .a = @splat(x), .b = x }; };
    pub const make_c = fn(x: i64) callconv(.c): S24 { return .{ .a = x, .b = x, .c = x }; };
    pub const small_c = fn(x: i32) callconv(.c): S8 { return .{ .a = x, .b = x + 1 }; };
    pub const use = fn(x: i64): i64 {
        let p = make(x);
        return p.b;
    };
    pub const use_c = fn(x: i64): i64 {
        let s = make_c(x);
        return s.c;
    };
    pub const use_small = fn(x: i32): i32 {
        let s = small_c(x);
        return s.b;
    };
)"};

[[nodiscard]] auto ir_for(std::string_view triple) -> std::string {
    auto                             ctx{helpers::program(PROGRAM, {}, triple)};
    const target::target_options     target_opts{.triple_str = std::string{triple},
                                                 .level      = target::opt_level::O0};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O0};
    return UNWRAP(helpers::emit_library_text(*ctx, target_opts, opt_opts, false));
}

// The body of the function `name`, from its `define` to the closing brace
[[nodiscard]] auto body_of(std::string_view ir, std::string_view name) -> std::string {
    const auto wanted{fmt::format("@{}(", name)};
    for (usize at{ir.find(wanted)}; at != std::string_view::npos; at = ir.find(wanted, at + 1)) {
        const auto start{ir.rfind('\n', at) + 1};
        if (!stdx::string::substr(ir, start, at - start).starts_with("define")) { continue; }
        return std::string{stdx::string::substr(ir, start, ir.find("\n}", at) - start)};
    }
    FAIL("no definition of " << name);
    return {};
}

[[nodiscard]] auto copies_in(std::string_view body) -> usize {
    usize count{0};
    for (usize at{body.find("llvm.memcpy")}; at != std::string_view::npos;
         at = body.find("llvm.memcpy", at + 1)) {
        ++count;
    }
    return count;
}

} // namespace

TEST_CASE(
    "a placed call passes its slot as the result pointer, and a result slot is that pointer") {
    const auto placed{ir_for("x86_64-pc-windows-msvc")};

    // Placed, the caller's local is the result pointer, and the callee writes through its own
    for (const auto name : {"use", "make", "use_c", "make_c"}) {
        CAPTURE(name);
        CHECK(copies_in(body_of(placed, name)) == 0);
        CHECK_FALSE(body_of(placed, name).contains("agg.tmp"));
        CHECK_FALSE(body_of(placed, name).contains("abi.tmp"));
    }
    CHECK(body_of(placed, "use").contains("sret(%"));
    CHECK_FALSE(body_of(placed, "make").contains("%result = alloca"));

    // A result returned in registers is stored into the slot as before
    CHECK(body_of(placed, "use_small").contains("store "));
    CHECK(body_of(placed, "small_c").contains("%result = alloca"));
}

TEST_CASE("placed calls and result slots give the same values") {
    constexpr std::string_view source{R"(
        const P = struct { a: [8]i64, b: i64 };
        const S24 = extern struct { a: i64, b: i64, c: i64 };
        const S8 = extern struct { a: i32, b: i32 };
        const make = fn(x: i64): P { return .{ .a = @splat(x), .b = x + 1 }; };
        const make_c = fn(x: i64) callconv(.c): S24 { return .{ .a = x, .b = x, .c = x + 2 }; };
        const small_c = fn(x: i32) callconv(.c): S8 { return .{ .a = x, .b = x + 3 }; };
        const use = fn(x: i64): i64 {
            let p = make(x);
            return p.b + p.a[7];
        };
        const use_c = fn(x: i64): i64 {
            let s = make_c(x);
            return s.c;
        };
        const use_small = fn(x: i32): i32 {
            let s = small_c(x);
            return s.b;
        };
        pub const main = fn(): i32 {
            return @intCast(i32, use(10) + use_c(20)) + use_small(30); // 21 + 22 + 33
        };
    )"};
    CHECK(helpers::compile_and_run(source) == 21 + 22 + 33);
}

} // namespace ghoti::tests

namespace ghoti::tests {

namespace {

// The bytes `body`'s allocas of an array of `elements` elements take, by their count
[[nodiscard]] auto array_allocas(std::string_view body, std::string_view elements) -> usize {
    const auto wanted{fmt::format("alloca [{} x ", elements)};
    usize      n{0};
    for (auto at{body.find(wanted)}; at != std::string_view::npos; at = body.find(wanted, at + 1)) {
        ++n;
    }
    return n;
}

[[nodiscard]] auto program_ir(std::string_view source) -> std::string {
    auto                             ctx{helpers::program(source, {}, "x86_64-unknown-linux-gnu")};
    const target::target_options     target_opts{.triple_str = "x86_64-unknown-linux-gnu",
                                                 .level      = target::opt_level::O0};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O0};
    return UNWRAP(helpers::emit_library_text(*ctx, target_opts, opt_opts, false));
}

} // namespace

TEST_CASE("a binding of a call or a literal is written in place at O0") {
    const auto ir{program_ir(R"(
        const Big = struct { a: [64]u64, b: u64 };
        const lit = fn(x: u64): Big { return .{ .a = @splat(x), .b = x }; };
        const build = fn(x: u64): Big {
            let mut r: Big = .{ .a = undefined, .b = 0 };
            r.b = x;
            return r;
        };
        const chain = fn(x: u64): Big {
            if (x > 3) return lit(x);
            return build(x);
        };
        pub const user = fn(x: u64): u64 {
            let v = chain(x);
            return v.b;
        };
        // Nothing can see `w` while its new value is made
        pub const reassign = fn(x: u64): u64 {
            let mut w = lit(x);
            w = lit(x + 1);
            w = .{ .a = @splat(x), .b = x + 2 };
            return w.b;
        };
    )")};
    for (const auto name : {"user", "chain", "lit", "build", "reassign"}) {
        CAPTURE(name);
        CHECK(copies_in(body_of(ir, name)) == 0);
        CHECK_FALSE(body_of(ir, name).contains("agg.tmp"));
    }
}

TEST_CASE("a state built from splatted arrays holds each array once") {
    const auto ir{program_ir(R"(
        const N = 4096;
        const Cell = enum { unclaimed, border };
        const Color = struct { r: u8, g: u8, b: u8, a: u8 };
        const white: Color = .{ .r = 255, .g = 255, .b = 255, .a = 255 };
        const State = struct { grid: [N]Cell, pixels: [N]Color, dirty: bool };

        const make = fn(): State {
            let mut grid: [N]Cell = @splat(.unclaimed);
            let mut pixels: [N]Color = @splat(white);
            for (grid, 0..) |&mut cell, i| {
                if (i < 64) cell = .border;
            }
            return .{ .grid = grid, .pixels = pixels, .dirty = true };
        };
        pub const run = fn(): u8 {
            let s = make();
            return s.pixels[100].g;
        };
    )")};

    // The arrays live in the caller's state, which `make` writes through, and nothing is copied
    const auto made{body_of(ir, "make")};
    CHECK(array_allocas(made, "4096") == 0);
    CHECK(copies_in(made) == 0);
    CHECK(copies_in(body_of(ir, "run")) == 0);
}

} // namespace ghoti::tests

namespace ghoti::tests {

TEST_CASE("a future awaited fresh is built in the awaiting frame, and a frame starts zeroed") {
    const auto ir{program_ir(R"(
        const leaf = async fn(x: u64): u64 {
            let mut buf: [512]u64 = @splat(x);
            buf[1] = 2;
            return buf[3] + buf[1];
        };
        const mid = async fn(x: u64): u64 { return leaf(x).await + leaf(x + 1).await; };
        const count = gen fn(limit: u64): u64 {
            let mut buf: [512]u64 = @splat(limit);
            yield buf[0];
        };
        pub const step = fn(cx: &mut builtin.Context): bool {
            let mut f = mid(3);
            let mut g = count(4);
            _ = g.next();
            return match (f.poll(cx)) {
                .ready => true,
                .pending => false,
            };
        };
    )")};

    // Each frame is made where it's used, from the constructor's own result slot on
    CHECK(copies_in(body_of(ir, "step")) == 0);
    CHECK(copies_in(body_of(ir, "mid")) == 0);
    CHECK(copies_in(body_of(ir, "leaf")) == 0);
    CHECK(copies_in(body_of(ir, "count")) == 0);
    for (usize at{ir.find("define")}; at != std::string_view::npos;
         at = ir.find("define", at + 1)) {
        const auto line{stdx::string::substr(ir, at, ir.find('(', at) - at)};
        if (!line.contains(".resume.")) { continue; }
        const auto name{stdx::string::substr(line, line.find('@') + 1)};
        CAPTURE(name);
        CHECK(copies_in(body_of(ir, name)) == 0);
    }
    // A frame starts zeroed by a fill, not a copy of a zero constant
    CHECK(body_of(ir, "mid").contains("llvm.memset"));
    CHECK_FALSE(ir.contains(".agg.init"));
}

} // namespace ghoti::tests
