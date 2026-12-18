#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/analysis_run.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("Cast builtins fold at compile time") {
    const auto run{helpers::analyze_accepted(R"(
        const E = enum : u8 { a = 1, b = 4 };
        const a: u8 = @intCast(300 - 100);
        const b = @truncate(u8, @as(u16, 0x1234));
        const c = @truncate(i8, @as(u16, 0xff));
        const d = @bitCast(u32, @as(f32, 1.5));
        const f = @intFromFloat(i32, @as(f64, -3.75));
        const i = @intFromBool(u8, true);
        const l = @backingInt(E.b);
        const n = @bitCast(i32, @as(u32, 0xffffffff));
        const k = @boolFromInt(@as(u8, 3));
    )")};
    CHECK(run.int_value("a") == 200);
    CHECK(run.int_value("b") == 0x34);
    CHECK(run.int_value("c") == -1);
    CHECK(run.int_value("d") == 0x3fc00000);
    CHECK(run.int_value("f") == -3);
    CHECK(run.int_value("i") == 1);
    CHECK(run.int_value("l") == 4);
    CHECK(run.int_value("n") == -1);
    CHECK(run.gir().contains("const k: bool = true"));
}

TEST_CASE("A one-argument cast takes the type it is used as") {
    const auto run{helpers::analyze_accepted(R"(
        pub const narrow = fn(x: i32): u8 {
            let a: u8 = @intCast(x);
            return a;
        };
        pub const flag = fn(b: bool): u32 { return @intFromBool(b); };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("int_cast u8 param.0"));
    CHECK(gir.contains("int_cast u32 param.0"));
    CHECK(gir.contains("integer value out of range for target type"));
}

TEST_CASE("A one-argument cast with nothing to take a type from is reported") {
    const auto run{helpers::analyze_rejected(R"(
        pub const f = fn(x: i32): void {
            let a = @intCast(x);
        };
    )")};
    CHECK(run.codes() == std::vector{error::TYPE_MISMATCH});
    CHECK(run.messages().front() ==
          "cannot infer the target type of '@intCast' here; write '@intCast(T, x)'");
}

TEST_CASE("A known integer out of a cast's range is reported") {
    const auto run{helpers::analyze_rejected("const a = @intCast(u8, 300);")};
    CHECK(run.codes() == std::vector{error::COMPTIME_EVALUATION_FAILED});
    CHECK(run.messages().front() ==
          "Integer value 300 is out of range for target type 'u8' in @intCast");
}

TEST_CASE("A runtime cast of a known operand folds only a float or backing conversion") {
    const auto run{helpers::analyze_accepted(R"(
        const half = fn(x: f64): f64 { return x / 2.0; };
        pub const f = fn(): i32 {
            return @intCast(i32, @sizeOf(u64)) + @intFromFloat(i32, half(9.0));
        };
    )")};
    const auto gir{run.gir()};

    // The integer cast stays a cast of a constant, with no range check
    CHECK(gir.contains("int_cast i32 8"));
    CHECK_FALSE(gir.contains("integer value out of range"));

    // The float conversion folds, the call it read still made
    CHECK(gir.contains("call @half(9)"));
    CHECK_FALSE(gir.contains("widen_cast.checked i32"));
}

TEST_CASE("A range used as a value is the array of the values it takes") {
    const auto run{helpers::analyze_accepted(R"(
        const down: [3]usize = 3..0;
        const typed: [4]u8 = 2..6;
        pub const first: i32 = down[0];
        pub const count: i32 = down.len;
        pub const last: i32 = typed[3];
    )")};
    CHECK(run.int_value("first") == 3);
    CHECK(run.int_value("count") == 3);
    CHECK(run.int_value("last") == 5);
}

TEST_CASE("A range a for iterates is known whatever its other iterables lower to") {
    const auto run{helpers::analyze_accepted(R"(
        pub const f = fn(): i32 {
            let arr: [3]i32 = .{ 1, 1, 1 };
            let mut sum: i32 = 0;
            for (0..3, blk: {
                for (0..3) |_| {}
                break :blk arr;
            }) |_, v| { sum += v; }
            return sum;
        };
    )")};
    CHECK(run.gir().contains("fn f"));
}

TEST_CASE("An integer cast to an enum checks it lands on a variant") {
    const auto run{helpers::analyze_accepted(R"(
        const E = enum : u8 { a = 1, b = 4 };
        pub const f = fn(x: u8): E { return @fromBackingInt(E, x); };
    )")};
    const auto gir{run.gir()};
    CHECK(gir.contains("bit_cast enum : u8 param.0"));
    CHECK(gir.contains("invalid enum value"));
}

TEST_CASE("`@ptrFromInt` of a negative number folds to its pointer-width bits") {
    const auto run{helpers::analyze_accepted(R"(
        const all_ones: ^mut opaque = @ptrFromInt(^mut opaque, -1);
        const address = @intFromPtr(all_ones);
    )")};
    CHECK(run.int_text("address") == "18446744073709551615");
}

TEST_CASE("@backingInt and @fromBackingInt sema validation") {
    SECTION("Enums, packed aggregates, and tagged unions have backing integers") {
        helpers::expect_accepted(R"(
            const E = enum : u8 { x, y };
            const P = packed struct { a: u3, b: u5, };
            const U = union(enum) { a: i32, b: f32, };
            pub const test_fn = fn(): void {
                let e: u8 = @backingInt(E.y);
                let f: E = @fromBackingInt(1);
                let g = @fromBackingInt(E, 0u8);
                let mut p: P = .{ .a = 1, .b = 2 };
                let h: u8 = @backingInt(p);
                let i: P = @fromBackingInt(h);
                let mut u: U = .{ .a = 1 };
                let j: i32 = @backingInt(u);
            };
        )");
    }

    SECTION("@as from an enum to an integer is rejected in favor of @backingInt") {
        helpers::expect_diagnostics(
            R"(
            const E = enum { x, y };
            pub const test_fn = fn(): void {
                let a = @as(i32, E.x);
            };
        )",
            sema::diagnostic{
                "`@as` cannot convert an enum to an integer; use `@backingInt` instead",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 24UZ}});
    }

    SECTION("A known enum value does not convert to an integer or float (#1333)") {
        helpers::expect_diagnostics(
            R"(
            const E = enum : u64 { x, y };
            const take = fn(n: i32): i32 { return n; };
            const k: u64 = E.y;
            pub const test_fn = fn(): void {
                _ = take(E.x);
                let f: f64 = E.x;
            };
        )",
            sema::diagnostic{"Cannot assign 'E' to 'u64' (conversion from enum 'E' to integer "
                             "'u64' requires an explicit cast; use @backingInt for an explicit "
                             "conversion)",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 12UZ}},
            sema::diagnostic{"Argument 1 of type 'E' is not assignable to parameter type 'i32' "
                             "in call to 'take' (conversion from enum 'E' to integer 'i32' "
                             "requires an explicit cast; use @backingInt for an explicit "
                             "conversion)",
                             sema::error::TYPE_MISMATCH,
                             std::pair{5UZ, 24UZ}},
            sema::diagnostic{
                "Cannot assign 'E' to 'f64'", sema::error::TYPE_MISMATCH, std::pair{6UZ, 16UZ}});
    }

    SECTION("@as from an integer to an enum is rejected in favor of @fromBackingInt") {
        helpers::expect_diagnostics(
            R"(
            const E = enum { x, y };
            pub const test_fn = fn(): void {
                let b = @as(E, 1);
            };
        )",
            sema::diagnostic{
                "`@as` cannot convert an integer to an enum; use `@fromBackingInt` instead",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 24UZ}});
    }

    SECTION("@backingInt of a type with no backing integer fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let c = @backingInt(5);
            };
        )",
            sema::diagnostic{
                "`@backingInt` operand must be an enum, a packed struct or union, or a "
                "tagged union; found 'comptime_int'",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 36UZ}});
    }

    SECTION("@fromBackingInt cannot build a tagged union") {
        helpers::expect_diagnostics(
            R"(
            const U = union(enum) { a: i32, b: f32, };
            pub const test_fn = fn(): void {
                let d = @fromBackingInt(U, 1);
            };
        )",
            sema::diagnostic{"`@fromBackingInt` target must be an enum or a packed struct or "
                             "union; found 'U'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 40UZ}});
    }

    SECTION("@fromBackingInt rejects an operand wider than the backing integer") {
        helpers::expect_diagnostics(
            R"(
            const P = packed struct { a: u8, };
            pub const test_fn = fn(w: u16): void {
                let d = @fromBackingInt(P, w);
            };
        )",
            sema::diagnostic{"`@fromBackingInt` operand must be an integer assignable to 'u8', the "
                             "backing integer of 'P'; found 'u16'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 43UZ}});
    }
}

TEST_CASE("@boolFromInt and @intFromBool sema validation") {
    SECTION("Valid @boolFromInt on integer and pointer succeeds") {
        helpers::expect_accepted(R"(
            pub const test_fn = fn(): void {
                let a: bool = @boolFromInt(10);
                let mut x: i32 = 42;
                let b: bool = @boolFromInt(^x);
            };
        )");
    }

    SECTION("@boolFromInt with invalid operand fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let b = @boolFromInt(1.5f64);
            };
        )",
            sema::diagnostic{"`@boolFromInt` operand must be an integer or pointer; found 'f64'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 37UZ}});
    }

    SECTION("Valid @intFromBool with explicit and context-inferred type succeeds") {
        helpers::expect_accepted(R"(
            pub const test_fn = fn(): void {
                let a = @intFromBool(i32, true);
                let b = @intFromBool(u8, false);
                let c: i64 = @intFromBool(true);
            };
        )");
    }

    SECTION("@intFromBool with non-integer target fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @intFromBool(bool, true);
            };
        )",
            sema::diagnostic{"`@intFromBool` target must be an integer type; found 'bool'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 37UZ}});
    }

    SECTION("@intFromBool with non-bool operand fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @intFromBool(i32, 42);
            };
        )",
            sema::diagnostic{"`@intFromBool` operand must be of type 'bool'; found 'comptime_int'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 42UZ}});
    }

    SECTION("@as to bool is rejected with suggestion to use @boolFromInt") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @as(bool, 5);
            };
        )",
            sema::diagnostic{"`@as` cannot convert to `bool`; use `@boolFromInt` instead",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 24UZ}});
    }

    SECTION("@as from bool is rejected with suggestion to use @intFromBool") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @as(i32, true);
            };
        )",
            sema::diagnostic{"`@as` cannot convert from `bool`; use `@intFromBool` instead",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 24UZ}});
    }
}

TEST_CASE("Cast rejection diagnostics in type checker") {
    SECTION("Narrowing integer conversion explains truncation and suggests @intCast or @truncate") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: i64): void {
                let mut y: i32 = x;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'i64' to 'i32' (narrowing conversion from "
                "'i64' to 'i32' may truncate high bits; use @intCast for a checked conversion or "
                "@truncate to discard high bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 33UZ}});
    }

    SECTION("Signedness change with same width explains value change and suggests @intCast or "
            "@bitCast") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: u32): void {
                let mut y: i32 = x;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'u32' to 'i32' (conversion from 'u32' to "
                "'i32' changes signedness and may change the represented value; use @intCast for a "
                "checked conversion or @bitCast to reinterpret the bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 33UZ}});
    }

    SECTION("Narrowing and sign change explains both and suggests @intCast or @truncate") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: u64): void {
                let mut y: i32 = x;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'u64' to 'i32' (conversion from 'u64' to "
                "'i32' narrows width and changes signedness; use @intCast for a checked conversion "
                "or @truncate to discard high bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 33UZ}});
    }

    SECTION("Signed to unsigned widening explains negative values and suggests @intCast") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: i16): void {
                let mut y: u32 = x;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'i16' to 'u32' (conversion from signed "
                "'i16' "
                "to unsigned 'u32' cannot represent negative values; use @intCast for a checked "
                "conversion)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 33UZ}});
    }

    SECTION("Float narrowing suggests @floatCast") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: f64): void {
                let mut y: f32 = x;
            };
        )",
            sema::diagnostic{
                "Cannot assign 'f64' to 'f32' (narrowing conversion from "
                "'f64' to 'f32' may lose precision; use @floatCast for an explicit conversion)",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 33UZ}});
    }

    SECTION("Call argument mismatch includes cast reason") {
        helpers::expect_diagnostics(
            R"(
            const take_i32 = fn(x: i32): void {};
            const f = fn(x: i64): void {
                take_i32(x);
            };
        )",
            sema::diagnostic{
                "Argument 1 of type 'i64' is not assignable to parameter type 'i32' in call to "
                "'take_i32' (narrowing conversion from 'i64' to 'i32' may truncate high bits; use "
                "@intCast for a checked conversion or @truncate to discard high bits)",
                sema::error::TYPE_MISMATCH,
                std::pair{3UZ, 25UZ}});
    }

    SECTION("Return value mismatch includes cast reason") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: i64): i32 {
                return x;
            };
        )",
            sema::diagnostic{
                "Return value of type 'i64' is not assignable to function return type 'i32' "
                "(narrowing conversion from 'i64' to 'i32' may truncate high bits; use @intCast "
                "for a checked conversion or @truncate to discard high bits)",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{2UZ, 16UZ}});
    }
}

TEST_CASE("`@ptrCast`/`@alignCast`/`@intFromPtr` reject a non-pointer operand") {
    SECTION("`@ptrCast` rejects a `&`-reference operand") {
        CHECK(helpers::raised(R"(
            pub const main = fn(): i32 {
                let p: ^opaque = @ptrCast(^opaque, &42);
                return 0;
            };
        )",
                              sema::error::TYPE_MISMATCH));
    }

    SECTION("`@ptrCast` rejects a plain integer operand") {
        CHECK(helpers::raised(R"(
            pub const main = fn(): i32 {
                let p: ^opaque = @ptrCast(^opaque, 42);
                return 0;
            };
        )",
                              sema::error::TYPE_MISMATCH));
    }

    SECTION("`@ptrCast` rejects a non-pointer target type") {
        CHECK(helpers::raised(R"(
            pub const main = fn(): i32 {
                let mut x: i32 = 5;
                let v: i32 = @ptrCast(i32, ^x);
                return 0;
            };
        )",
                              sema::error::TYPE_MISMATCH));
    }

    SECTION("`@alignCast` rejects a `&`-reference operand") {
        CHECK(helpers::raised(R"(
            pub const main = fn(): i32 {
                let p: ^opaque = @alignCast(^opaque, &42);
                return 0;
            };
        )",
                              sema::error::TYPE_MISMATCH));
    }

    SECTION("`@intFromPtr` rejects a `&`-reference operand") {
        CHECK(helpers::raised(R"(
            pub const main = fn(): i32 {
                let n: usize = @intFromPtr(&42);
                return 0;
            };
        )",
                              sema::error::TYPE_MISMATCH));
    }

    SECTION("`@ptrCast` with a real pointer operand still succeeds") {
        helpers::expect_accepted(R"(
            pub const main = fn(): i32 {
                let mut x: i32 = 5;
                let p: ^opaque = @ptrCast(^opaque, ^x);
                return 0;
            };
        )");
    }
}

TEST_CASE("Cast type checking") {
    SECTION("Valid pointer cast succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(p: ^mut i32): ^i32 {
                return @ptrCast(^i32, p);
            };
        )");
    }

    SECTION("Valid const pointer cast succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(p: ^i32): ^mut i32 {
                return @constCast(p);
            };
        )");
    }

    SECTION("Casting away const from pointer without constCast fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^i32): ^mut i32 {
                return @ptrCast(^mut i32, p);
            };
        )",
            sema::diagnostic{"Cannot cast away const from pointer without @constCast",
                             sema::error::ILLEGAL_CONST_CAST,
                             std::pair{2UZ, 42UZ}});
    }

    SECTION("Casting between typed pointer and opaque pointer succeeds") {
        helpers::expect_accepted(R"(
            const to_opaque = fn(p: ^i32): ^opaque {
                return @ptrCast(^opaque, p);
            };
            const from_opaque = fn(p: ^mut opaque): ^mut i32 {
                return @ptrCast(^mut i32, p);
            };
        )");
    }

    SECTION("Casting away const via opaque pointer without constCast fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(p: ^opaque): ^mut i32 {
                return @ptrCast(^mut i32, p);
            };
        )",
            sema::diagnostic{"Cannot cast away const from pointer without @constCast",
                             sema::error::ILLEGAL_CONST_CAST,
                             std::pair{2UZ, 42UZ}});
    }
}

TEST_CASE("Implicit numeric widening conversions") {
    helpers::expect_accepted(R"(
        pub const test_fn = fn(): void {
            let val_u8: u8 = 'a';
            let val_u32: u32 = val_u8;
            let val_u64: u64 = val_u32;
            let val_usize: usize = val_u8;

            let val_i32: i32 = 42;
            let val_i64: i64 = val_i32;
            let val_isize: isize = val_i32;

            let val_f32: f32 = 3.14f32;
            let val_f64: f64 = val_f32;
        };
    )");
}

TEST_CASE("Explicit numeric casting via @as") {
    helpers::expect_accepted(R"(
        pub const test_fn = fn(): void {
            let small_u8: u8 = 100;
            let widen_u32 = @as(u32, small_u8);
            let widen_u64 = @as(u64, widen_u32);

            let s_i32: i32 = -5;
            let widen_i64 = @as(i64, s_i32);

            let float_val: f64 = 9.99;
            let int_from_float = @intFromFloat(i32, float_val);
            let float_from_int = @as(f64, int_from_float);
        };
    )");
}

TEST_CASE("Explicit narrowing via @as is rejected") {
    helpers::expect_diagnostics(
        R"(
        pub const test_fn = fn(): void {
            let big_u64: u64 = 1000;
            let narrow_u8 = @as(u8, big_u64);
        };
    )",
        sema::diagnostic{"integer value 1000 is out of range for type 'u8'",
                         sema::error::LITERAL_OUT_OF_RANGE,
                         std::pair{3UZ, 36UZ}});
}

TEST_CASE("Explicit sign change via @as is rejected") {
    helpers::expect_diagnostics(
        R"(
        pub const test_fn = fn(): void {
            let s_i32: i32 = -5;
            let u_u32 = @as(u32, s_i32);
        };
    )",
        sema::diagnostic{"integer value -5 is out of range for type 'u32'",
                         sema::error::LITERAL_OUT_OF_RANGE,
                         std::pair{3UZ, 33UZ}});
}

TEST_CASE("Non-widenable implicit integer narrowing fails without @as") {
    helpers::expect_diagnostics(
        R"(
        pub const test_fn = fn(): void {
            let mut big: u64 = 100;
            let mut small: u8 = big;
        };
    )",
        sema::diagnostic{
            "Cannot assign 'u64' to 'u8' (narrowing conversion from 'u64' "
            "to 'u8' may truncate high bits; use @intCast for a checked conversion or @truncate to "
            "discard high bits)",
            sema::error::TYPE_MISMATCH,
            std::pair{3UZ, 32UZ}});
}

TEST_CASE("Explicit reference construction from value types") {
    helpers::expect_accepted(R"(
        pub const take_ref = fn(r: &i32): i32 {
            return *r;
        };

        pub const take_mut_ref = fn(r: &mut i32): void {
            *r = 42;
        };

        pub const caller = fn(): i32 {
            let mut x: i32 = 10;
            let res1 = take_ref(&x);
            take_mut_ref(&mut x);
            let mut r_var: &i32 = &x;
            return res1 + *r_var;
        };

        const val: i32 = 10;
        const r_const: &i32 = &val;
    )");
}

TEST_CASE("A value passed for a `&mut T` parameter isn't borrowed implicitly") {
    helpers::expect_diagnostics(
        R"(
        pub const take_ref = fn(r: &mut i32): i32 {
            return *r;
        };

        pub const caller = fn(): i32 {
            let mut x: i32 = 10;
            return take_ref(x);
        };
    )",
        sema::diagnostic{"Argument 1 of type 'i32' is not assignable to parameter type '&mut i32' "
                         "in call to 'take_ref'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{7UZ, 28UZ}});
}

TEST_CASE("Implicit reference type construction via declaration is rejected") {
    helpers::expect_diagnostics(
        R"(
        pub const caller = fn(): void {
            let mut x: i32 = 10;
            let mut r_var: &i32 = x;
        };
    )",
        sema::diagnostic{
            "Cannot assign 'i32' to '&i32'", sema::error::TYPE_MISMATCH, std::pair{3UZ, 34UZ}});
}

TEST_CASE("Explicit reference construction in struct field initialization") {
    helpers::expect_accepted(R"(
        const RefHolder = struct { r: &i32 };
        const val: i32 = 10;
        const h = RefHolder{ .r = &val };
    )");
}

TEST_CASE("Taking a reference to an already-reference-typed value is rejected") {
    helpers::expect_diagnostics(
        R"(
        pub const take_ref = fn(r: &i32): i32 {
            return *r;
        };

        pub const caller = fn(r: &i32): i32 {
            return take_ref(&r);
        };
    )",
        sema::diagnostic{"Cannot take a reference to an already-reference-typed value; "
                         "pass it directly to alias the same referent",
                         sema::error::ILLEGAL_REFERENCE_TO_REFERENCE,
                         std::pair{6UZ, 28UZ}});
}

TEST_CASE("Const mismatch in implicit mutable reference produces diagnostic error") {
    helpers::expect_diagnostics(
        R"(
            pub const take_mut_ref = fn(r: &mut i32): void {
                *r = 42;
            };

            pub const caller = fn(const_ref: &i32): void {
                take_mut_ref(const_ref);
            };
        )",
        sema::diagnostic{"Argument 1 of type '&i32' is not assignable to parameter type "
                         "'&mut i32' in call to 'take_mut_ref'",
                         sema::error::TYPE_MISMATCH,
                         std::pair{6UZ, 29UZ}});
}

TEST_CASE("@intFromFloat and @floatFromInt sema validation") {
    SECTION("Explicit and context-inferred targets succeed") {
        helpers::expect_accepted(R"(
            pub const test_fn = fn(f: f32, n: i64): void {
                let a = @intFromFloat(i32, f);
                let b: u8 = @intFromFloat(1.5);
                let c = @floatFromInt(f64, n);
                let d: f32 = @floatFromInt(3);
                let e = @as(f64, 1i32);
            };
        )");
    }

    SECTION("@as from a float to an integer is rejected in favor of @intFromFloat") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(f: f32): void {
                let a = @as(i32, f);
            };
        )",
            sema::diagnostic{
                "`@as` cannot convert a float to an integer; use `@intFromFloat` instead",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 24UZ}});
    }

    SECTION("@as from an integer to a float that can't hold it exactly is rejected") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(n: i64): void {
                let a = @as(f64, n);
            };
        )",
            sema::diagnostic{
                "`@as` cannot convert 'i64' to 'f64' exactly; use `@floatFromInt` instead",
                sema::error::TYPE_MISMATCH,
                std::pair{2UZ, 24UZ}});
    }

    SECTION("@intFromFloat with a non-float operand fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @intFromFloat(i32, 1);
            };
        )",
            sema::diagnostic{"`@intFromFloat` operand must be a float; found 'comptime_int'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 43UZ}});
    }

    SECTION("@floatFromInt with a non-float target fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a = @floatFromInt(i32, 1);
            };
        )",
            sema::diagnostic{"`@floatFromInt` target must be a float type; found 'i32'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 38UZ}});
    }

    SECTION("An out-of-range constant @intFromFloat is a compile error") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a: u8 = @intFromFloat(256.0);
            };
        )",
            sema::diagnostic{
                "Float value 256 is out of range for target type 'u8' in @intFromFloat",
                sema::error::COMPTIME_EVALUATION_FAILED,
                std::pair{2UZ, 42UZ}});
    }
}

TEST_CASE("@intCast sema type checking") {
    SECTION("Valid integer casts succeed") {
        helpers::expect_accepted(R"(
            const f = fn(x: usize, y: i64, z: u32): i32 {
                let mut a: i32 = @intCast(i32, x);
                let mut b: u8 = @intCast(u8, y);
                let mut c: i32 = @intCast(i32, z);
                let mut d: usize = @intCast(usize, a);
                return a;
            };
        )");
    }

    SECTION("Non-integer target type is rejected") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: i32): void {
                let mut y: bool = @intCast(bool, x);
            };
        )",
            sema::diagnostic{"`@intCast` target must be an integer type; found 'bool'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 43UZ}});
    }

    SECTION("Non-integer operand type is rejected") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(b: bool): void {
                let mut y: i32 = @intCast(i32, b);
            };
        )",
            sema::diagnostic{"`@intCast` operand must be an integer type; found 'bool'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 47UZ}});
    }

    SECTION("Comptime value out of range fails evaluation") {
        helpers::expect_diagnostics(
            R"(
            const x: u8 = @intCast(u8, 300);
        )",
            sema::diagnostic{"Integer value 300 is out of range for target type 'u8' in @intCast",
                             sema::error::COMPTIME_EVALUATION_FAILED,
                             std::pair{1UZ, 39UZ}});
    }

    SECTION("Negative comptime value out of range for unsigned fails evaluation") {
        helpers::expect_diagnostics(
            R"(
            const x: u32 = @intCast(u32, -5);
        )",
            sema::diagnostic{"Integer value -5 is out of range for target type 'u32' in @intCast",
                             sema::error::COMPTIME_EVALUATION_FAILED,
                             std::pair{1UZ, 41UZ}});
    }

    SECTION("Fitting comptime value succeeds") {
        helpers::expect_accepted(R"(
            const x: u8 = @intCast(u8, 200);
            const y: i32 = @intCast(i32, 1000);
        )");
    }
}

TEST_CASE("@truncate sema validation") {
    SECTION("Valid @truncate with narrower target succeeds") {
        helpers::expect_accepted(R"(
            pub const test_fn = fn(): void {
                let a: u16 = 0x1234u16;
                let b = @truncate(u8, a);
                let c: u8 = @truncate(a);
            };
        )");
    }

    SECTION("@truncate with non-integer target fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a: u16 = 100u16;
                let b = @truncate(bool, a);
            };
        )",
            sema::diagnostic{"`@truncate` target must be an integer type; found 'bool'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 34UZ}});
    }

    SECTION("@truncate with non-integer operand fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let b = @truncate(u8, true);
            };
        )",
            sema::diagnostic{"`@truncate` operand must be an integer type; found 'bool'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 38UZ}});
    }

    SECTION("@truncate with equal width succeeds") {
        helpers::expect_accepted(R"(
            pub const test_fn = fn(): void {
                let a: u128 = 100u128;
                let b = @truncate(u128, a);
                let c: i128 = @truncate(a);
            };
        )");
    }

    SECTION("@truncate with wider target fails with suggestion to use @as") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let a: u16 = 100u16;
                let b = @truncate(u32, a);
            };
        )",
            sema::diagnostic{"`@truncate` target type 'u32' is wider than 'u16'; use `@as` instead",
                             sema::error::TYPE_MISMATCH,
                             std::pair{3UZ, 24UZ}});
    }

    SECTION("@truncate with untyped integer literal operand fails") {
        helpers::expect_diagnostics(
            R"(
            pub const test_fn = fn(): void {
                let b = @truncate(u8, 42);
            };
        )",
            sema::diagnostic{"`@truncate` operand must be an integer type; found 'comptime_int'",
                             sema::error::TYPE_MISMATCH,
                             std::pair{2UZ, 38UZ}});
    }
}

TEST_CASE("Context-inferred 1-argument casts sema type checking") {
    SECTION("1-arg @intCast in all 5 target contexts") {
        helpers::expect_accepted(R"(
            const Point = struct {
                x: i32,
                y: u16,
            };

            const target_fn = fn(val: i32): i32 {
                return val;
            };

            const f = fn(len: usize): i32 {
                // 1. Typed let/let mut declaration
                let mut a: i32 = @intCast(len);
                let b: u16 = @intCast(len);

                // 2. Assignment RHS
                a = @intCast(len);

                // 3. Call argument
                let r: i32 = target_fn(@intCast(len));

                // 4. Struct initializer field
                let pt = Point{
                    .x = @intCast(len),
                    .y = @intCast(len),
                };

                // 5. Return expression
                return @intCast(len);
            };
        )");
    }

    SECTION("1-arg @as in target contexts") {
        helpers::expect_accepted(R"(
            const take64 = fn(x: i64): i64 {
                return x;
            };

            const f = fn(x: i32): i64 {
                let mut a: i64 = @as(x);
                a = @as(x);
                let r: i64 = take64(@as(x));
                return @as(x);
            };
        )");
    }

    SECTION("1-arg @bitCast in target contexts") {
        helpers::expect_accepted(R"(
            const take_u32 = fn(x: u32): u32 {
                return x;
            };

            const f = fn(x: i32): u32 {
                let mut a: u32 = @bitCast(x);
                a = @bitCast(x);
                let r: u32 = take_u32(@bitCast(x));
                return @bitCast(x);
            };
        )");
    }

    SECTION("Unconstrained contexts produce clear diagnostic") {
        const auto diags_int = helpers::resolve_diags(R"(
            const f = fn(): void {
                let x = @intCast(42);
            };
        )");
        CHECK(diags_int.message_contains(
            "cannot infer the target type of '@intCast' here; write '@intCast(T, x)'"));

        const auto diags_as = helpers::resolve_diags(R"(
            const f = fn(): void {
                let x = @as(42);
            };
        )");
        CHECK(diags_as.message_contains(
            "cannot infer the target type of '@as' here; write '@as(T, x)'"));

        const auto diags_bit = helpers::resolve_diags(R"(
            const f = fn(): void {
                let x = @bitCast(42);
            };
        )");
        CHECK(diags_bit.message_contains(
            "cannot infer the target type of '@bitCast' here; write '@bitCast(T, x)'"));

        const auto diags_ret_auto = helpers::resolve_diags(R"(
            const f = fn(): auto {
                return @intCast(42);
            };
        )");
        CHECK(diags_ret_auto.message_contains(
            "cannot infer the target type of '@intCast' here; write '@intCast(T, x)'"));
    }

    SECTION("Target validation applies to inferred target") {
        const auto diags = helpers::resolve_diags(R"(
            const f = fn(): void {
                let mut b: bool = @intCast(42);
            };
        )");
        CHECK(diags.message_contains("`@intCast` target must be an integer type; found 'bool'"));
    }

    SECTION("Operand validation applies to 1-arg operand") {
        const auto diags = helpers::resolve_diags(R"(
            const f = fn(b: bool): void {
                let mut x: i32 = @intCast(b);
            };
        )");
        CHECK(diags.message_contains("`@intCast` operand must be an integer type; found 'bool'"));
    }
}

TEST_CASE("Guards an integer -> exhaustive-enum cast with a panic") {
    auto ctx{helpers::checked_program(R"(
        const Color = enum : i32 { red, green, blue };
        const pick = fn(n: i32): Color { return @fromBackingInt(Color, n); };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "pick")};
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("panic_handler"));
}

TEST_CASE("Does not guard a cast to a non-exhaustive enum") {
    auto ctx{helpers::checked_program(R"(
        const Color = enum { red, green, blue, _ };
        const pick = fn(n: i32): Color { return @fromBackingInt(Color, n); };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "pick")};
    CHECK_FALSE(dump_text.contains("panic_handler"));
}

TEST_CASE("Omits the guard when the value is a known-good constant") {
    auto ctx{helpers::checked_program(R"(
        const Color = enum { red, green, blue };
        const pick = fn(): Color { return @fromBackingInt(Color, 1); };
    )")};

    const auto dump_text{helpers::dump_named_fn(*ctx, "pick")};
    CHECK_FALSE(dump_text.contains("panic_handler"));
}

TEST_CASE("Compile-time casts of known values fold") {
    const auto run{helpers::analyze_accepted(R"(
        const P = packed struct { a: u4, b: u4 };
        const g: i32 = 1;
        const packed_bits = @backingInt(P{ .a = 1, .b = 2 });
        const not_null: i32 = if (@boolFromInt(^g)) 1 else 0;
        const undefined_lanes = fn(): i32 {
            const v: @Vector(2, i32) = undefined;
            const w: @Vector(2, i64) = @intCast(v);
            const x: u64 = @bitCast(@as(@Vector(2, u32), undefined));
            return 1;
        };
        const lanes_ok = undefined_lanes();
        const through_const = fn(): i32 {
            const x: i32 = 7;
            const p = @constCast(^x);
            return *p;
        };
        const read_back = through_const();
    )")};
    CHECK(run.int_value("packed_bits") == 33);
    CHECK(run.int_value("not_null") == 1);
    CHECK(run.int_value("lanes_ok") == 1);
    CHECK(run.int_value("read_back") == 7);
}

TEST_CASE("A cast around an inferred `@as` and a slice literal by field names are rejected") {
    CHECK(helpers::raised("const f = fn(x: i32): u8 { return @intCast(@as(x)); };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const f = fn(): void { const s: []i32 = &.{ .x = 1 }; };",
                          sema::error::TYPE_MISMATCH));
}

} // namespace ghoti::tests
