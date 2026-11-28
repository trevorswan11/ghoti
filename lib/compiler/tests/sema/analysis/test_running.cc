#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/utility.hh>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"

namespace ghoti::tests {

namespace {

// Two modules spelled alike number their AST nodes alike
constexpr std::string_view TWIN{R"(
    const apply = fn(comptime f: auto): i32 { return f(); };
    pub const get = fn(): i32 { return apply(fn(): i32 { return 1; }); };
)"};

} // namespace

TEST_CASE("A global holding a function as a callable is built with its trampoline", "[uir]") {
    CHECK(helpers::uir_compile_and_run(R"(
        const inc = fn(a: i32): i32 { return a + 1; };
        const dbl = fn(a: i32): i32 { return a * 2; };
        const Fixed: ^fn(a: i32): i32 = ^inc;
        let mut by_ptr: ^fn(a: i32): i32 = ^inc;
        let mut by_val: fn(a: i32): i32 = inc;
        pub const main = fn(): i32 {
            let a = Fixed(1) + (*Fixed)(2);
            let b = by_ptr(3) + by_val(4);
            by_ptr = ^dbl;
            by_val = dbl;
            return a + b + by_ptr(5) + by_val(6);
        };
    )") == (2 + 3) + (4 + 5) + 10 + 12);
}

TEST_CASE("A top-level type first reached in a compile-time call isn't that call's", "[uir]") {
    // Both types' methods were once named for `pick`, and the runtime calls met in one symbol
    CHECK(helpers::uir_compile_and_run(R"(
        const S = struct {
            pub const get = fn(&self): i32 { return 1; };
        };
        const T = struct {
            pub const get = fn(&self): i32 { return 2; };
        };
        const pick = fn(): comptime_int {
            const s: S = .{};
            const t: T = .{};
            return s.get() + t.get();
        };
        pub const main = fn(): i32 {
            const n = pick();
            let s: S = .{};
            let t: T = .{};
            return s.get() * 10 + t.get() + n;
        };
    )") == 12 + 3);

    // One function passed to a compile-time call twice stays one function
    DISCARD(helpers::uir_accepted(R"(
        const Order = enum : i32 { lt = -1, eq = 0, gt = 1 };
        const symbol = fn(comptime func: auto, comptime name: [:0]u8): void {
            @export(func, .{ .name = name, .linkage = .weak, .visibility = .hidden });
        };
        const ge = fn(a: i32, b: i32): Order { return if (a < b) .lt else .gt; };
        comptime {
            symbol(ge, "gt");
            symbol(ge, "ge");
        }
    )"));
}

TEST_CASE("A known array's or string's `.ptr` reads its elements", "[uir]") {
    CHECK(helpers::uir_compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [3]u8{ 1, 2, 3 };
            let p = a.ptr;
            return @intCast(i32, p[1]);
        };
    )") == 2);
    CHECK(helpers::uir_compile_and_run(R"(
        pub const main = fn(): i32 {
            let msg = "hi";
            let p = msg.ptr;
            return @intCast(i32, p[1]);
        };
    )") == 'i');
    CHECK(helpers::uir_compile_and_run(R"(
        pub const main = fn(): i32 {
            let msg: []u8 = "hi";
            let p = msg.ptr;
            return @intCast(i32, p[0]);
        };
    )") == 'h');
}

TEST_CASE("A `match` arm's @branchHint weights the test leading to it", "[uir]") {
    const auto run{helpers::uir_accepted(R"(
        pub const classify = fn(x: i32): i32 {
            let mut out: i32 = 20;
            match (x) {
                0 => {
                    @branchHint(.unlikely);
                    out = 10;
                },
                _ => {},
            };
            return out;
        };
    )")};
    bool       weighted{false};
    for (const auto fn : run.out().gir->get_functions()) {
        for (const auto seg : fn->get_segments()) {
            for (const auto inst : seg->get_instructions()) {
                if (inst->branch_weights) {
                    weighted = true;
                    CHECK(inst->branch_weights->first < inst->branch_weights->second);
                }
            }
        }
    }
    CHECK(weighted);
}

TEST_CASE("A string spelling a function's symbol is still a string", "[uir]") {
    DISCARD(helpers::uir_accepted(R"(
        const symbol = fn(comptime func: auto, comptime name: [:0]u8): void {
            @export(func, .{ .name = name, .linkage = .weak, .visibility = .hidden });
        };
        const g = fn(x: u32): u32 { return x; };
        comptime { symbol(g, "g"); }
    )"));
}

TEST_CASE("Compile-time copies of functions from two modules keep apart", "[uir]") {
    std::string twin_b{TWIN};
    twin_b.replace(twin_b.find("return 1;"), 9, "return 2;");
    CHECK(helpers::uir_compile_and_run(
              R"(
                  import "a.gh" as a;
                  import "b.gh" as b;
                  pub const main = fn(): i32 { return a.get() * 10 + b.get(); };
              )",
              {helpers::mock_file{.path = "a.gh", .source = TWIN},
               helpers::mock_file{.path = "b.gh", .source = twin_b}}) == 12);
}

TEST_CASE("A dereferenced pointer's fields and elements are addressed in its pointee", "[uir]") {
    CHECK(helpers::uir_compile_and_run(R"(
        const Point = struct { x: i32, y: i32 };
        const TABLE: [3]i32 = .{ 1, 2, 3 };
        const bump_y = fn(pt: ^mut Point): void { (*pt).y = (*pt).y + 10; };
        pub const main = fn(): i32 {
            let mut p = Point{ .x = 1, .y = 2 };
            bump_y(^mut p);
            let t = ^TABLE;
            return p.y + (*t)[2];
        };
    )") == 15);
}

TEST_CASE("A UIR-built program links builtins UIR Sema built", "[uir]") {
    CHECK(helpers::uir_compile_and_run(R"(
        const wide = fn(a: u128, b: u128): u128 { return a / b; };
        pub const main = fn(): i32 {
            let x: u128 = 1;
            return @intCast(i32, wide(x << 100, @as(u128, 3) << 98));
        };
    )") == 1);
}

} // namespace ghoti::tests
