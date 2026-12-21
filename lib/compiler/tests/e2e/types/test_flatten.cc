#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/module/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A '@[flatten]' field's fields are reached from the type that holds it (#1168)") {
    CHECK(helpers::compile_and_run(R"(
        const Key = extern struct { code: u32, mods: u16 };
        const Mouse = extern struct { x: i16, y: i16 };
        const Event = extern struct {
            kind: c_int,
            @[flatten] body: extern union { key: Key, mouse: Mouse },
            @[flatten] tail: extern struct { stamp: u64 },
        };
        // A flattened field's own flattened fields are reached too
        const Wrap = struct { @[flatten] ev: Event, extra: u8 };

        const known: Event = .{
            .kind = 2,
            .body = .{ .key = .{ .code = 7, .mods = 1 } },
            .tail = .{ .stamp = 9 },
        };

        pub const main = fn(): i32 {
            comptime { @assert(known.key.code == 7 and known.stamp == 9); }
            let mut e: Event = .{
                .kind = 1,
                .body = .{ .key = .{ .code = 40, .mods = 2 } },
                .tail = .{ .stamp = 5 },
            };
            e.key.code += 1;
            e.stamp = 100;
            let p = ^mut e;
            p.key.mods = 3;
            let code: ^mut u32 = ^mut e.key.code;
            *code += 1;
            let mut w: Wrap = .{ .ev = e, .extra = 0 };
            w.mouse.x = 2;
            // The field's own name still reaches the same storage
            if (e.body.key.code != 42 or e.key.mods != 3 or e.tail.stamp != 100) { return 1; }
            if (w.ev.body.mouse.x != 2 or w.stamp != 100) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A flattened bit-packed struct's fields are read and written as the holder's own") {
    CHECK(helpers::compile_and_run(R"(
        // What C's `struct { int kind; unsigned ready : 1; unsigned level : 7; }` lays out
        const Flags = extern struct {
            kind: c_int,
            @[flatten] bits: packed struct(u32) { ready: u1, level: u7, rest: u24 },
        };
        const known: Flags = .{ .kind = 1, .bits = .{ .ready = 1, .level = 9, .rest = 0 } };

        pub const main = fn(): i32 {
            comptime {
                @assert(known.level == 9);
                @assert(@bitOffsetOf(Flags, "ready") == 32);
                @assert(@bitOffsetOf(Flags, "level") == 33);
                @assert(@bitOffsetOf(Flags, "rest") == 40);
                @assert(@hasField(Flags, "level"));
            }
            let mut f: Flags = .{ .kind = 2, .bits = .{ .ready = 0, .level = 3, .rest = 0 } };
            f.ready = 1;
            f.level += 40;
            let p = ^mut f;
            p.rest = 5;
            if (f.bits.ready != 1 or f.bits.level != 43 or f.bits.rest != 5) { return 1; }
            if (f.level != 43 or p.ready != 1) { return 2; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("The field builtins take a name a '@[flatten]' field brings in") {
    helpers::expect_accepted(R"(
        const Event = extern struct {
            kind: c_int,
            @[flatten] body: extern union { key: u32, wheel: i16 },
            @[flatten] tail: extern struct { pad: u8, stamp: u64 },
        };
        const Wrap = extern struct { head: u64, @[flatten] ev: Event };
        comptime {
            @assert(@hasField(Event, "wheel") and !@hasField(Event, "nope"));
            @assert(@fieldType(Event, "stamp") == u64);
            @assert(@offsetOf(Event, "key") == 4);
            @assert(@offsetOf(Event, "stamp") == 16);
            @assert(@bitOffsetOf(Event, "stamp") == 128);
            @assert(@offsetOf(Wrap, "stamp") == 24);
            const fields = @typeInfo(Event).struct.fields;
            @assert(!fields[0].is_flattened and fields[1].is_flattened);
        }
    )");
}

TEST_CASE("'@[flatten]' is refused where it has nothing to reach or would clash") {
    SECTION("A name it brings in that the type already has") {
        const auto source{GENERATE(
            "const S = struct { x: i32, @[flatten] in: struct { x: i32 } }; const v: S = "
            "undefined;",
            "const S = struct { @[flatten] a: struct { x: i32 }, @[flatten] b: struct { x: u8 } };"
            " const v: S = undefined;")};
        CAPTURE(source);
        CHECK(helpers::raised(source, sema::error::DUPLICATE_FIELD));
    }

    SECTION("A field with no named fields, a tagged union's variant, and a bit-packed type") {
        const auto source{GENERATE(
            "const S = struct { @[flatten] n: i32 }; const v: S = undefined;",
            "const S = struct { @[flatten] t: struct { i32, u8 } }; const v: S = undefined;",
            "const S = struct { @[flatten] o: builtin.Option(i32) }; const v: S = undefined;",
            "const U = union(enum) { @[flatten] a: struct { x: i32 }, b: u8 };"
            " const v: U = undefined;",
            "const S = packed struct { @[flatten] a: packed struct { x: u4 }, b: u4 };"
            " const v: S = undefined;",
            "const S = struct { @[flatten] u: packed union { a: u8, b: i8 } };"
            " const v: S = undefined;",
            "@[flatten] const x = 3;")};
        CAPTURE(source);
        CHECK(helpers::raised(source, sema::error::ILLEGAL_ATTRIBUTE));
    }

    SECTION("An initializer names the field itself") {
        CHECK(helpers::raised(
            "const S = struct { @[flatten] in: struct { x: i32 } }; const v: S = .{ .x = 1 };",
            sema::error::MISSING_FIELD));
    }
}

} // namespace ghoti::tests
