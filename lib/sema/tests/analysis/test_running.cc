#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/utility.hh>

#include "helpers/analysis_run.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Two modules spelled alike number their AST nodes alike
constexpr std::string_view TWIN{R"(
    const apply = fn(comptime f: auto): i32 { return f(); };
    pub const get = fn(): i32 { return apply(fn(): i32 { return 1; }); };
)"};

} // namespace

TEST_CASE("A global holding a function as a callable is built with its trampoline") {
    CHECK(helpers::compile_and_run(R"(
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

TEST_CASE("A top-level type first reached in a compile-time call isn't that call's") {
    // Both types' methods were once named for `pick`, and the runtime calls met in one symbol
    CHECK(helpers::compile_and_run(R"(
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
    DISCARD(helpers::analyze_accepted(R"(
        const Order = enum : i32 { lt = -1, eq = 0, gt = 1 };
        const symbol = fn(comptime func: auto, comptime name: [:0]u8): void {
            @export(func, .{ .name = name, .linkage = .weak, .visibility = .hidden });
        };
        const ge = fn(a: i32, b: i32) callconv(.c): Order { return if (a < b) .lt else .gt; };
        comptime {
            symbol(ge, "gt");
            symbol(ge, "ge");
        }
    )"));
}

TEST_CASE("A known array's or string's `.ptr` reads its elements") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [3]u8{ 1, 2, 3 };
            let p = a.ptr;
            return @intCast(i32, p[1]);
        };
    )") == 2);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let msg = "hi";
            let p = msg.ptr;
            return @intCast(i32, p[1]);
        };
    )") == 'i');
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let msg: []u8 = "hi";
            let p = msg.ptr;
            return @intCast(i32, p[0]);
        };
    )") == 'h');
}

TEST_CASE("A `match` arm's @branchHint weights the test leading to it") {
    const auto run{helpers::analyze_accepted(R"(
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

TEST_CASE("A string spelling a function's symbol is still a string") {
    DISCARD(helpers::analyze_accepted(R"(
        const symbol = fn(comptime func: auto, comptime name: [:0]u8): void {
            @export(func, .{ .name = name, .linkage = .weak, .visibility = .hidden });
        };
        const g = fn(x: u32) callconv(.c): u32 { return x; };
        comptime { symbol(g, "g"); }
    )"));
}

TEST_CASE("Compile-time copies of functions from two modules keep apart") {
    std::string twin_b{TWIN};
    twin_b.replace(twin_b.find("return 1;"), 9, "return 2;");
    CHECK(helpers::compile_and_run(
              R"(
                  import "a.gh" as a;
                  import "b.gh" as b;
                  pub const main = fn(): i32 { return a.get() * 10 + b.get(); };
              )",
              {helpers::mock_file{.path = "a.gh", .source = TWIN},
               helpers::mock_file{.path = "b.gh", .source = twin_b}}) == 12);
}

TEST_CASE("A dereferenced pointer's fields and elements are addressed in its pointee") {
    CHECK(helpers::compile_and_run(R"(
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

TEST_CASE("A program links the builtins Sema built") {
    CHECK(helpers::compile_and_run(R"(
        const wide = fn(a: u128, b: u128): u128 { return a / b; };
        pub const main = fn(): i32 {
            let x: u128 = 1;
            return @intCast(i32, wide(x << 100, @as(u128, 3) << 98));
        };
    )") == 1);
}

TEST_CASE("A `for` capture of a slice or pointer element writes through it as the element does") {
    // The capture once read a `[]mut u8` element as `[]u8`
    CHECK(helpers::compile_and_run(R"(
        const bump = fn(s: []mut u8): void { s[0] += 1; };
        pub const main = fn(): i32 {
            let mut a: [2]u8 = .{ 1, 2 };
            let mut b: [2]u8 = .{ 3, 4 };
            let held: [2][]mut u8 = .{ &mut a, &mut b };
            for (held) |block| { bump(block); }
            let ends: [2]^mut u8 = .{ ^mut a[1], ^mut b[1] };
            for (ends) |end| { *end += 10; }
            for (held[0..]) |block| { block[0] += 1; }
            return a[0] + b[0] + a[1] + b[1];
        };
    )") == (3 + 5) + (12 + 14));
}

TEST_CASE("The `.ptr` of a `comptime` slice parameter is read where the program runs") {
    // The check of the generic's body, which knows no slice, once crashed making that address
    CHECK(helpers::compile_and_run(R"(
        const PRIMES: [4]u32 = .{ 2, 3, 5, 7 };
        const second = fn(comptime s: []u32): u32 {
            return *@ptrFromInt(^u32, @intFromPtr(s.ptr) + @sizeOf(u32));
        };
        pub const main = fn(): i32 { return @intCast(i32, second(comptime &PRIMES)); };
    )") == 3);
}

TEST_CASE("A global's address is an argument to a `comptime` parameter as it is written") {
    CHECK(helpers::compile_and_run(R"(
        const Pair = struct { x: u32, y: u32 };
        const PRIMES: [4]u32 = .{ 2, 3, 5, 7 };
        let LIMIT: u32 = 64;
        let mut COUNT: u32 = 5;
        let mut PAIR: Pair = .{ .x = 1, .y = 2 };
        let mut GRID: [3]u32 = .{ 1, 2, 3 };

        const last = fn(comptime s: []u32): u32 { return s[s.len - 1]; };
        const read = fn(comptime r: &u32): u32 { return *r; };
        const bump = fn(comptime r: &mut u32): void { *r += 1; };
        const at = fn(comptime p: ^mut u32): u32 { return *p; };

        pub const main = fn(): i32 {
            let a = last(&PRIMES) + read(&LIMIT);
            bump(&mut COUNT);
            bump(comptime &mut COUNT);
            let b = at(^mut COUNT) + read(&COUNT);
            bump(&mut PAIR.y);
            bump(&mut GRID[1]);
            let p = comptime ^mut GRID[2];
            *p += 10;
            return @intCast(i32, a + b + read(&PAIR.y) + read(&GRID[1]) + GRID[2]);
        };
    )") == (7 + 64) + (7 + 7) + 3 + 3 + 13);
}

TEST_CASE("A global's address at compile time doesn't reach what the global holds") {
    helpers::expect_diagnostics(
        R"(
        let mut COUNT: u32 = 5;
        pub const main = fn(): i32 {
            comptime { COUNT = 3; }
            return 0;
        };
    )",
        sema::diagnostic{sema::error::COMPTIME_EVALUATION_FAILED, std::pair{3UZ, 23UZ}});
    CHECK(helpers::raised(R"(
        let mut COUNT: u32 = 5;
        const peek = fn(comptime r: &u32): u32 { return comptime *r; };
        pub const main = fn(): i32 { return @intCast(i32, peek(&COUNT)); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    // A local has no address until the code runs
    CHECK(helpers::raised(R"(
        const read = fn(comptime r: &u32): u32 { return *r; };
        pub const main = fn(): i32 {
            let mut local: u32 = 3;
            local += 1;
            return @intCast(i32, read(&local));
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
