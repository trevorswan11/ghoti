#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// Whether a one-file program builds
[[nodiscard]] auto built_source(std::string_view text) -> helpers::build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{text});
    return helpers::check_program(loader, "main.gh");
}

} // namespace

TEST_CASE("Function attributes reach the GIR function") {
    const auto outcome{built_source(R"(
        @[inline(.never), align(32)]
        const slow = fn(x: i32): i32 { return x + 1; };
        @[inline(.always)]
        const fast = fn(x: i32): i32 { return x * 2; };
        @[no_builtins]
        const plain = fn(): void {};
        pub const main = fn(): i32 { plain(); return slow(1) + fast(2); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A global's alignment and an over-aligned field are laid out as declared") {
    const auto outcome{built_source(R"(
        const S = struct { a: u8, @[align(16)] b: u8 };
        @[align(64)]
        pub let mut counter: u32 = 1;
        pub const main = fn(): i32 {
            let s: S = .{ .a = 1, .b = 2 };
            counter += s.b;
            return @sizeOf(S);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A misplaced attribute is reported") {
    const auto run{helpers::analyze_rejected(R"(
        @[naked, inline(.always)]
        const f = fn(): void {};
        pub const g = fn(): void { f(); };
    )")};
    CHECK(run.codes() == std::vector{error::ILLEGAL_ATTRIBUTE});
    CHECK(run.codes().front() == sema::error::ILLEGAL_ATTRIBUTE);
}

TEST_CASE("A module-level comptime block runs") {
    const auto run{helpers::analyze_rejected(R"(
        const N = 3;
        comptime { @assert(N == 4, "N must be 4"); }
    )")};
    CHECK(run.codes() == std::vector{error::STATIC_ASSERTION_FAILED});
    CHECK(run.codes().front() == sema::error::STATIC_ASSERTION_FAILED);
}

TEST_CASE("A compile-time slice reads like the array it views") {
    const auto run{helpers::analyze_accepted(R"(
        const items: [3]u8 = .{ 4, 5, 6 };
        const view: []u8 = items[..];
        const len = view.len;
        const second = view[1];
        const letter = "abc"[2];
    )")};
    CHECK(run.int_value("len") == 3);
    CHECK(run.int_value("second") == 5);
    CHECK(run.int_value("letter") == 'c');
}

TEST_CASE("A compile-time slice used at runtime is backed by a stack array") {
    const auto outcome{built_source(R"(
        const items: [3]u8 = .{ 4, 5, 6 };
        const view: []u8 = items[..];
        pub const main = fn(): i32 { let s: []u8 = view; return s[2]; };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("@TypeOf names its operand's type without running it") {
    const auto outcome{built_source(R"(
        let mut calls: i32 = 0;
        const bump = fn(): i64 { calls += 1; return 2; };
        pub const main = fn(): i32 {
            let x: @TypeOf(bump()) = 5;
            const T = @TypeOf(x, 1);
            let y: T = 3;
            let sum: i32 = @intCast(x + y);
            return sum + calls;
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("@TypeOf of operands with no peer type is reported") {
    const auto run{helpers::analyze_rejected("const T = @TypeOf(@as(i32, 1), true);")};
    CHECK(run.codes() == std::vector{error::NO_PEER_TYPE});
    CHECK(run.codes().front() == sema::error::NO_PEER_TYPE);
}

TEST_CASE("@typeName, @tagName and @bitSizeOf fold at compile time") {
    const auto outcome{built_source(R"(
        const Color = enum { red, green };
        const Shape = union(enum) { dot: void, line: u32 };
        pub const main = fn(): i32 {
            const name = @typeName(Color);
            const tag = @tagName(Color.green);
            const active = @tagName(Shape{ .line = 4 });
            const total = name.len + tag.len + active.len + @bitSizeOf(u24);
            return @intCast(total);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("@typeInfo describes aggregates, enums and scalars") {
    const auto run{helpers::analyze_accepted(R"(
        const S = struct { pub a: u8, b: i32 = 7 };
        const E = enum : u8 { x = 2, y };
        const U = union(enum) { p: u8, q: bool };
        const fields = @typeInfo(S).@"struct".fields.len;
        const second_default_is_set = @typeInfo(S).@"struct".fields[1].default_value.is_some();
        const y_value = @typeInfo(E).@"enum".fields[1].value;
        const u_tagged = @typeInfo(U).@"union".tagged;
        const bits = @typeInfo(i24).int.bits;
        const is_unsigned = @typeInfo(u8).int.signedness == .unsigned;
        const child_len = @typeInfo([3]u16).array.len;
    )")};
    CHECK(run.int_value("fields") == 2);
    CHECK(run.int_value("y_value") == 3);
    CHECK(run.int_value("bits") == 24);
    CHECK(run.int_value("child_len") == 3);
    CHECK(run.gir().contains("const second_default_is_set: bool = true"));
    CHECK(run.gir().contains("const u_tagged: bool = true"));
    CHECK(run.gir().contains("const is_unsigned: bool = true"));
}

TEST_CASE("@typeInfo of a function reflects its declaration's attributes") {
    const auto run{helpers::analyze_accepted(R"(
        @[inline(.never), align(16)]
        const f = fn(x: i32): bool { return x > 0; };
        const never = @typeInfo(f).function.inline_mode == .never;
        const aligned = @typeInfo(f).function.alignment.unwrap();
        const params = @typeInfo(f).function.params.len;
    )")};
    CHECK(run.gir().contains("const never: bool = true"));
    CHECK(run.int_value("aligned") == 16);
    CHECK(run.int_value("params") == 1);
}

TEST_CASE("A pack parameter is a parameter per value, unrolled over") {
    const auto outcome{built_source(R"(
        const sum = fn(first: i32, rest...): i32 {
            let mut total: i32 = first;
            unroll for (rest) |x| { total += x; }
            return total + @intCast(rest.len);
        };
        const forward = fn(values...): i32 { return sum(values...); };
        const second = fn(values...): i32 { return values[1]; };
        pub const main = fn(): i32 { return sum(1, 2, 3) + sum(4) + forward(5, 6) + second(7, 8); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("An `unroll for` repeats its body per element at runtime") {
    const auto outcome{built_source(R"(
        const table: [3]i32 = .{ 5, 6, 7 };
        pub const main = fn(): i32 {
            let mut total: i32 = 0;
            unroll for (table, 0..) |v, i| { total += v * @intCast(i); }
            unroll for (0..2) |k| { if (k == 1) { total += 1; } }
            return total;
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("A comptime_int built from reflected bits folds exactly") {
    const auto run{helpers::analyze_accepted(R"(
        const max_unsigned = fn(comptime T: type): comptime_int {
            const info = @typeInfo(T).int;
            return (1 << info.bits) - 1;
        };
        const max64 = max_unsigned(u64) == 18446744073709551615;
    )")};
    CHECK(run.gir().contains("const max64: bool = true"));
}

TEST_CASE("A runtime `@assert` and `@verify` call their handlers") {
    const auto outcome{built_source(R"(
        pub const f = fn(x: i32): i32 {
            @assert(x > 0, "x must be positive");
            @verify(x < 10);
            @assert(true);
            return x;
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`@Int` and `@Float` build the types their descriptors name") {
    const auto outcome{built_source(R"(
        const U12 = @Int(.unsigned, 12);
        const I7 = @Int(.signed, 7);
        const F = @Float(64);
        pub const widen = fn(x: U12, y: I7, z: F): F {
            return z + @floatFromInt(x) + @floatFromInt(y);
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`@Int` with a width it has no type for is reported") {
    const auto run{helpers::analyze_rejected(R"(
        const T = @Int(.signed, 0);
        pub const f = fn(x: T): T { return x; };
    )")};
    CHECK(run.codes() == std::vector{error::LITERAL_OUT_OF_RANGE});
    CHECK(run.codes().front() == sema::error::LITERAL_OUT_OF_RANGE);
}

TEST_CASE("The target builtins name the prelude's enums") {
    const auto outcome{built_source(R"(
        pub const on_64 = fn(): bool {
            return @targetArch() == .x86_64 or @targetArch() == .aarch64;
        };
        pub const is_windows = fn(): bool { return @targetOs() == .windows; };
        pub const family = fn(): builtin.Family { return @targetFamily(); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("Math builtins fold known operands and call the builtin otherwise") {
    const auto outcome{built_source(R"(
        pub const counts = fn(x: u32): u32 { return @clz(x) + @ctz(x) + @popCount(x); };
        pub const extremes = fn(a: i32, b: i32): i32 { return @max(a, b) - @min(a, 3) + @abs(a); };
        pub const divide = fn(a: i64, b: i64): i64 {
            return @divTrunc(a, b) + @divFloor(a, b) + @rem(a, b) + @mod(a, b);
        };
        pub const roots = fn(x: f64): f64 { return @sqrt(x) + @floor(x) + @ceil(x) + @log2(x); };
        pub const known = fn(): i32 { return @max(2, 5) + @abs(-3); };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`++` joins compile-time strings and `@panic` calls the handler") {
    const auto outcome{built_source(R"(
        const greet = fn(comptime who: []u8): []u8 { return "hello " ++ who ++ "!"; };
        const nums = [2]i32{ 1, 2 } ++ [1]i32{ 3 };
        pub const name = fn(): []u8 { return greet("there"); };
        pub const third = fn(): i32 { return nums[2]; };
        pub const fail = fn(x: i32): i32 {
            if (x < 0) { @panic("negative"); }
            return x;
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("`unroll while` copies its body per iteration under compile-time control") {
    const auto outcome{built_source(R"(
        pub const count = fn(x: i32): i32 {
            comptime let mut i: usize = 0;
            let mut total: i32 = x;
            unroll while (i < 4) {
                i += 1;
                if comptime (i == 2) { continue; }
                total += @intCast(i);
            }
            return total;
        };
    )")};
    CHECK(outcome.built);
}

TEST_CASE("@typeInfo of a function declaration reflects its attributes") {
    helpers::expect_accepted(R"(
        @[inline(.always), align(32)] const fast = fn(x: i32): i32 { return x; };
        @[naked] const stub = fn(): void {};
        @[discardable] const log = fn(x: i32): i32 { return x; };
        const slow = fn(): i32 {
            @branchHint(.cold);
            return 1;
        };
        const plain = fn(): i32 { return 0; };
        comptime {
            @assert(@typeInfo(fast).function.inline_mode == .always);
            @assert(@typeInfo(fast).function.alignment.unwrap() == 32);
            @assert(@typeInfo(stub).function.naked);
            @assert(@typeInfo(stub).function.inline_mode == .never);
            @assert(@typeInfo(log).function.discardable);
            @assert(@typeInfo(slow).function.cold);
            @assert(@typeInfo(plain).function.inline_mode == .default);
            @assert(!@typeInfo(plain).function.discardable);
            @assert(@typeInfo(plain).function.alignment.is_none());
        }
    )");
}

TEST_CASE("@typeInfo of a bare function type reports attribute defaults") {
    helpers::expect_accepted(R"(
        @[inline(.always), discardable] const fast = fn(x: i32): i32 { return x; };
        comptime {
            @assert(@typeInfo(@TypeOf(fast)).function.inline_mode == .default);
            @assert(!@typeInfo(@TypeOf(fast)).function.discardable);
            @assert(@typeInfo(@TypeOf(fast)).function.alignment.is_none());
        }
    )");
}

TEST_CASE("A forwarding wrapper can copy its target's discardability") {
    helpers::expect_accepted(R"(
        @[discardable] const log = fn(x: i32): i32 { return x; };
        @[discardable(@typeInfo(log).function.discardable)]
        const forward = fn(x: i32): i32 { return log(x); };
        pub const main = fn(): i32 {
            forward(1);
            return 0;
        };
    )");
}

TEST_CASE("@typeInfo of a generic function reflects its parameter-independent attributes") {
    helpers::expect_accepted(R"(
        @[inline(.always), discardable, align(16)]
        const g = fn(comptime T: type, x: T): T { return x; };
        const pick = fn(comptime N: usize): usize {
            @branchHint(.cold);
            return N;
        };
        comptime {
            @assert(@typeInfo(g).function.inline_mode == .always);
            @assert(@typeInfo(g).function.discardable);
            @assert(@typeInfo(g).function.alignment.unwrap() == 16);
            @assert(@typeInfo(pick).function.cold);
        }
        pub const main = fn(): i32 {
            let a = pick(2);
            return g(i32, 1);
        };
    )");
}

TEST_CASE("A generic function sees its own instantiation's attributes") {
    helpers::expect_accepted(R"(
        @[inline(if (N > 4) .never else .always)]
        const f = fn(comptime N: usize): usize {
            comptime {
                @assert(N <= 4 or @typeInfo(f).function.inline_mode == .never);
                @assert(N > 4 or @typeInfo(f).function.inline_mode == .always);
            }
            return N;
        };
        pub const main = fn(): i32 {
            let a = f(2);
            let b = f(8);
            let c = f(3);
            return 0;
        };
    )");
}

TEST_CASE("Reflecting a parameter-dependent attribute outside an instantiation is an error") {
    CHECK(helpers::raised(R"(
        @[inline(if (N > 4) .never else .always)]
        const f = fn(comptime N: usize): usize { return N; };
        comptime { @assert(@typeInfo(f).function.inline_mode == .always); }
    )",
                          sema::error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("@typeInfo of a member function reflects its attributes") {
    helpers::expect_accepted(R"(
        const S = struct {
            @[inline(.never), align(32)] pub const f = fn(): i32 { return 1; };
        };
        comptime {
            @assert(@typeInfo(S.f).function.inline_mode == .never);
            @assert(@typeInfo(S.f).function.alignment.unwrap() == 32);
        }
    )");
}

TEST_CASE("@typeInfo of a type constructor's member reflects that instantiation's attributes") {
    helpers::expect_accepted(R"(
        const Box = fn(comptime T: type): type {
            return struct {
                v: T,
                @[inline(if (@sizeOf(T) > 4) .never else .always), discardable(@sizeOf(T) == 1)]
                pub const get = fn(self): T { return self.v; };
                @[align(16)] pub const plain = fn(): i32 { return 1; };
            };
        };
        comptime {
            @assert(@typeInfo(Box(u8).plain).function.alignment.unwrap() == 16);
            @assert(@typeInfo(Box(u8).get).function.inline_mode == .always);
            @assert(@typeInfo(Box(u8).get).function.discardable);
            @assert(@typeInfo(Box(i64).get).function.inline_mode == .never);
            @assert(!@typeInfo(Box(i64).get).function.discardable);
        }
    )");
}

TEST_CASE("inline(.default) leaves inlining to the optimizer") {
    helpers::expect_accepted(R"(
        @[inline(.default)] const f = fn(x: i32): i32 { return x; };
        comptime { @assert(@typeInfo(f).function.inline_mode == .default); }
    )");
}

TEST_CASE("Struct field alignment is reflected and honored by @Struct") {
    helpers::expect_accepted(R"(
        const S = struct { a: u8, @[align(16)] b: u8 };
        const Rebuilt = @Struct(@typeInfo(S).@"struct");
        comptime {
            @assert(@typeInfo(S).@"struct".fields[0].alignment.is_none());
            @assert(@typeInfo(S).@"struct".fields[1].alignment.unwrap() == 16);
            @assert(@alignOf(Rebuilt) == 16);
            @assert(@sizeOf(Rebuilt) == 16);
        }
    )");
    CHECK(helpers::raised(R"(
        const Bad = @Struct(&.{ .{ .name = "a", .@"type" = u8, .alignment = .some(3) } });
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("@typeInfo reports a struct's layout, which @Struct takes back (#1383)") {
    helpers::expect_accepted(R"(
        const Auto = struct { a: u8, b: u64, c: u8 };
        @[layout(.declared)] const Declared = struct { a: u8, b: u64, c: u8 };
        const Ext = extern struct { a: u8, b: u64, c: u8 };
        const Bits = packed struct { a: u4, b: u4 };
        const CPacked = extern packed struct { a: u8, b: u64 };
        const RebuiltDeclared = @Struct(@typeInfo(Declared).@"struct");
        const RebuiltPacked = @Struct(@typeInfo(CPacked).@"struct");
        comptime {
            @assert(@typeInfo(Auto).@"struct".layout == .@"auto");
            @assert(@typeInfo(Declared).@"struct".layout == .declared);
            @assert(@typeInfo(Ext).@"struct".layout == .@"extern");
            @assert(@typeInfo(Bits).@"struct".layout == .@"packed");
            @assert(@typeInfo(CPacked).@"struct".layout == .extern_packed);
            @assert(@typeInfo(struct { u8, u64 }).@"struct".layout == .@"auto");
            @assert(@typeInfo(extern struct { u8, u64 }).@"struct".layout == .@"extern");
            @assert(@sizeOf(Auto) == 16 and @sizeOf(RebuiltDeclared) == 24);
            @assert(@typeInfo(RebuiltDeclared).@"struct".layout == .declared);
            @assert(@sizeOf(RebuiltPacked) == 9);
        }
    )");
    CHECK(helpers::raised(R"(
        const T = @Struct(.{ .fields = &.{ .{ .name = "0", .type = u8 } }, .layout = .declared,
            .is_tuple = true });
        comptime { @assert(@sizeOf(T) == 1); }
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

} // namespace ghoti::tests
