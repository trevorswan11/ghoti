#include <algorithm>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A closure may capture a local generic (#627)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let f = fn(x: auto): i32 { return x; };
            let g = fn(y: auto): i32 { return f(y); };
            return g(5);
        };
    )") == 5);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const f = fn(x: auto): i32 { return x; };
            let g = fn(y: i32): i32 { return f(y) + f(@as(u8, 2)); };
            return g(5);
        };
    )") == 7);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let k: i32 = 3;
            let f = fn(x: auto): i32 { return x + k; };
            let g = fn(y: auto): i32 { return f(y); };
            return g(5);
        };
    )") == 8);
}

TEST_CASE("@embed of a type or a function is a diagnostic (#628)") {
    const auto arg{GENERATE(as<std::string_view>{}, "@TypeOf(main)", "main", "i32")};
    CHECK(helpers::raised(
        fmt::format("pub const main = fn(): i32 {{ let a = @embed({}); _ = a; return 0; }};", arg),
        sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A generic signature type can't read a runtime parameter's value (#629)") {
    CHECK(helpers::raised(R"(
        const S = struct { v: i32, pub const g = fn(&self, rest...): self { return self; }; };
        pub const main = fn(): i32 { let s: S = .{ .v = 1 }; _ = s.g(2); return 0; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised(R"(
        const S = struct { v: i32, pub const g = fn(&self): self { return self; }; };
        pub const main = fn(): i32 { let s: S = .{ .v = 1 }; _ = s.g(); return 0; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised(R"(
        const f = fn(x: i32, rest...): x { return x; };
        pub const main = fn(): i32 { return f(1, 2); };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));

    // Types alone, and compile-time parameters, are fine
    CHECK(helpers::compile_and_run(R"(
        const S = struct { v: i32, pub const g = fn(&self, rest...): @TypeOf(self) { return self; }; };
        pub const main = fn(): i32 { let s: S = .{ .v = 4 }; return s.g(2).v; };
    )") == 4);
    CHECK(helpers::compile_and_run(R"(
        const f = fn(comptime n: usize, rest...): [n]u8 { return undefined; };
        pub const main = fn(): i32 { return @intCast(f(2, 1).len); };
    )") == 2);
}

TEST_CASE("An unwrap through an impl missing `branch` is reported, not an assert (#631)") {
    CHECK(helpers::raised(R"(
        const R = union(enum) { val: i32, fail: u8 };
        impl builtin.Unwrappable for R {
            const Output = i32;
            const Residual = u8;
            pub const r = fn(&self): builtin.Flow(&i32, u8) { return .{ .@"break" = 1 }; };
        }
        const g = fn(m: R): i32 { return m!; };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::MISSING_IMPL_METHOD));
}

TEST_CASE("A pointer becomes a `dyn` only for a type that implements its interface (#630)") {
    CHECK(helpers::raised(R"(
        const A = interface { pub const total = fn(&self): i32; };
        const S = struct { s: i32, pub const total = fn(&self): i32 { return self.s; }; };
        pub const main = fn(): i32 { let s = S{ .s = 7 }; let v: &dyn A = &s; return v.total(); };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised(R"(
        const A = interface { pub const add = fn(&mut self, n: i32): void; };
        const S = struct { s: i32 };
        const fill = fn(a: &mut dyn A): void { a.add(1); };
        pub const main = fn(): i32 { let mut s = S{ .s = 0 }; fill(&mut s); return 0; };
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::compile_and_run(R"(
        const A = interface { pub const total = fn(&self): i32; };
        const S = struct { s: i32 };
        impl A for S { pub const total = fn(&self): i32 { return self.s; }; }
        pub const main = fn(): i32 { let s = S{ .s = 7 }; let v: &dyn A = &s; return v.total(); };
    )") == 7);
}

TEST_CASE("A range used as a value is bounded and built from a constant (#632)") {
    CHECK(helpers::raised("const T = 4..4000000000000000000000;\n"
                          "pub const main = fn(): i32 { return @intCast(T[3]); };",
                          sema::error::RANGE_VALUE_TOO_LARGE));
    CHECK(helpers::raised("pub const main = fn(): i32 { let t: [3]u8 = 254..257; return t[0]; };",
                          sema::error::LITERAL_OUT_OF_RANGE));

    // A long one is copied from a hidden global, so it compiles quickly and reads back right
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { const t = 4..100000; return @intCast(t[99995] % 100); };
    )") == 99);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let t: [20]f32 = 1..21; return @intFromFloat(t[19]); };
    )") == 20);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut t: [20]mut u8 = 0..20;
            t[1] = 40;
            return @intCast(t[1] + t[19]);
        };
    )") == 59);
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { let t = 30..=10; return @intCast(t[20]); };
    )") == 10);
}

TEST_CASE("A closure capturing its own binding has no compile-time value (#646)") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let log = 0;
            let pick = fn(x: i32): i32 { return pick(x) + log; };
            comptime pick;
            return 0;
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("A failing return value under errdefer is reported, not an assert (#634)") {
    CHECK(helpers::raised(R"(
        const R = union(enum) { ok: i32, err: u8 };
        impl builtin.Unwrappable for R {
            const Output = i32;
            const Residual = u8;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {
                return match (self) {
                    .ok(|&mut? v|) => .{ .@"continue" = v },
                    .err(|e|) => .{ .@"break" = e },
                };
            };
        }
        impl builtin.Rewrappable for R {
            const From = u8;
            pub const from_residual = fn(r: u8): @This() { return .{ .err = r }; };
        }
        const work = fn(mode: i32): R {
            errdefer |e| _ = e;
            return R{ .ok = 1384892415700278303 };
        };
        pub const main = fn(): i32 { _ = work(1); return 0; };
    )",
                          sema::error::LITERAL_OUT_OF_RANGE));
}

TEST_CASE("A type where a compile-time integer belongs is a diagnostic (#649)") {
    CHECK(helpers::raised(R"(
        const build = fn(): u8 { let buf: [4]mut u8 = .{ 0, 0, 0, 0 }; return buf[i32]; };
        const x = build();
    )",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const f = fn(p: ^align(u32) u32): u32 { return 0; };",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const V = @Vector(u32, 0);", sema::error::TYPE_USED_AS_VALUE));
}

TEST_CASE("Compile-time patterns before a runtime-valued one keep their order (#650)") {
    CHECK(helpers::compile_and_run(R"(
        const k = fn(n: i32, m: i32): i32 { return match (n) { 0, m => 1, 5 => 2, _ => 3 }; };
        pub const main = fn(): i32 { return k(0, 9) * 100 + k(9, 9) * 10 + k(5, 9); };
    )") == 112);
    CHECK(helpers::compile_and_run(R"(
        const k = fn(n: i32, m: i32): i32 { return match (n) { 1, 2, m => 1, 3 => 2, _ => 3 }; };
        pub const main = fn(): i32 { return k(2, 9) * 100 + k(3, 3) * 10 + k(4, 9); };
    )") == 113);
    CHECK(helpers::raised("const k = fn(n: i32, m: i32): i32 { return match (n) { 0, m => 1 }; };",
                          sema::error::MISSING_FIELD));
}

TEST_CASE("An anonymous type only in a signature still gets its fields (#651)") {
    CHECK(helpers::compile_and_run(R"(
        const a = fn(x: i32, b: union(enum) { b: void }): i32 { return x; };
        const s = fn(x: [2]struct { b: i32 }): i32 { return 0; };
        const e = fn(x: enum { b }): struct { c: u8 } { return undefined; };
        pub const main = fn(): i32 { return 4; };
    )") == 4);
}

TEST_CASE("errdefer needs a result that can be tested for a failure (#652)") {
    constexpr std::string_view rewrap{R"(
        const R = union(enum) { ok: i32, err: u8 };
        impl builtin.Rewrappable for R {
            const From = u8;
            pub const from_residual = fn(r: u8): @This() { return .{ .err = r }; };
        }
    )"};
    CHECK(
        helpers::raised(fmt::format("{}const f = fn(): R {{ errdefer _ = 0; return R{{ .ok = 1 }}; "
                                    "}};\npub const main = fn(): i32 {{ _ = f(); return 0; }};",
                                    rewrap),
                        sema::error::ERRDEFER_IN_INFALLIBLE_FN));
    CHECK(helpers::raised(R"(
        const f = fn(): auto { errdefer _ = 0; return 1; };
        pub const main = fn(): i32 { _ = f(); return 0; };
    )",
                          sema::error::ERRDEFER_IN_INFALLIBLE_FN));

    // An inferred result that is fallible runs its errdefer on a failure
    CHECK(helpers::compile_and_run(fmt::format(R"({}
        impl builtin.Unwrappable for R {{
            const Output = i32;
            const Residual = u8;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? i32, u8) {{
                return match (self) {{
                    .ok(|&mut? v|) => .{{ .@"continue" = v }},
                    .err(|e|) => .{{ .@"break" = e }},
                }};
            }};
        }}
        let mut hits: i32 = 0;
        const f = fn(n: i32): auto {{
            errdefer |e| hits += @as(i32, e);
            if (n > 0) {{ return R{{ .err = 7 }}; }}
            return R{{ .ok = n }};
        }};
        pub const main = fn(): i32 {{ _ = f(1); _ = f(0); return hits; }};
    )",
                                               rewrap)) == 7);
}

TEST_CASE("A `?` through an incomplete Rewrappable impl is reported, not an assert (#656)") {
    const auto from{GENERATE(as<std::string_view>{}, "const From = 0;", "const From = u8;")};
    CHECK(helpers::raised(fmt::format(R"(
            const Custom = union(enum) {{ failure: u8 }};
            impl builtin.Unwrappable for Custom {{ const Output = i32; const Residual = u8; }}
            impl builtin.Rewrappable for Custom {{ {} }}
            const step = fn(x: i32): Custom {{ return .{{ .failure = 1 }}; }};
            const run = fn(): Custom {{ _ = step(0)?; return .{{ .failure = 0 }}; }};
        )",
                                      from),
                          sema::error::MISSING_IMPL_METHOD));
}

TEST_CASE("An undefined compile-time value is reported where a known one is needed (#657)") {
    CHECK(helpers::raised("const E = enum : u32 { A = undefined, B };\nconst x = E.B;",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        const f = fn(comptime s: bool): i32 { if (s and true) { return 1; } return 0; };
        pub const main = fn(): i32 { return f(undefined); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        const f = fn(comptime s: bool): i32 { if (s or false) { return 1; } return 0; };
        pub const main = fn(): i32 { return f(undefined); };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("An untyped number read from a runtime struct is reported (#658)") {
    CHECK(helpers::raised("const S = struct { a: comptime_float };\n"
                          "const get = fn(s: S): u8 { return s.a; };",
                          sema::error::COMPTIME_EVALUATION_FAILED));

    // An untyped integer is held as an `i32`, which converts to the target, as a global's `&22`
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: comptime_int };
        const get = fn(s: S): u8 { return s.a; };
        const N = &-3;
        pub const main = fn(): i32 { const x: i64 = N; return get(.{ .a = 200 }) + @as(i32, @intCast(x)); };
    )") == 197);
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: comptime_float };
        const get = fn(s: S): f32 { return s.a; };
        pub const main = fn(): i32 { return @intFromFloat(get(.{ .a = 2.5 }) * 2.0); };
    )") == 5);

    // A compile-time one is still known
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: comptime_int };
        const s = S{ .a = 6 };
        pub const main = fn(): i32 { return s.a; };
    )") == 6);
}

TEST_CASE("A field's anonymous enum and array-held aggregates are resolved with it (#664)") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: enum { x, y } };
        pub const main = fn(): i32 { let s: S = .{ .a = .y }; return if (s.a == .y) 1 else 0; };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: [2]struct { b: i32 }, c: [0]enum { a } };
        const fill = fn(a: []mut S): void { @memset(a, undefined); };
        pub const main = fn(): i32 {
            let s: S = .{ .a = .{ .{ .b = 3 }, .{ .b = 4 } }, .c = undefined };
            return s.a[1].b;
        };
    )") == 4);
}

TEST_CASE("An interface method type reading a parameter is reported, not an assert (#665)") {
    CHECK(helpers::raised("const Iter = interface { const next = fn(Item): Item; };",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised("const I = interface { const next = fn(&self, x: i32): x; };",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));

    // A generic method is typed per call, and a plain one still checks
    CHECK(helpers::compile_and_run(R"(
        const I = interface {
            const pick = fn(&self, comptime T: type, x: T): T;
            const next = fn(&self, x: i32): i32;
        };
        const S = struct { v: i32 };
        impl I for S {
            pub const pick = fn(&self, comptime T: type, x: T): T { return x; };
            pub const next = fn(&self, x: i32): i32 { return x + self.v; };
        }
        pub const main = fn(): i32 { let s = S{ .v = 1 }; return s.next(s.pick(i32, 2)); };
    )") == 3);
}

TEST_CASE("An impl can't name a type local to the function it's written in (#666)") {
    CHECK(helpers::raised(R"(
        const F = interface { const f = fn(&self): i32; };
        pub const main = fn(): i32 {
            const Point = struct { x: i32 };
            impl F for Point { pub const f = fn(&self): i32 { return self.x; }; }
            let p = Point{ .x = 9 };
            return p.f();
        };
    )",
                          sema::error::ORPHAN_IMPL));

    // One for a module-level type may still be written there
    CHECK(helpers::compile_and_run(R"(
        const F = interface { const f = fn(&self): i32; };
        const Point = struct { x: i32 };
        pub const main = fn(): i32 {
            impl F for Point { pub const f = fn(&self): i32 { return self.x; }; }
            let p = Point{ .x = 9 };
            return p.f();
        };
    )") == 9);
}

TEST_CASE("A large zero-size array is passed without visiting each element (#672)") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(x: [2147483648]u0, y: i32): [3]u0 { _ = x; _ = y; return undefined; };
        const g = fn(y: i32, e: struct {}): i32 { _ = e; return y; };
        pub const main = fn(): i32 { _ = f(undefined, 5); return g(5, .{}); };
    )") == 5);
}

TEST_CASE("Generic recursion past the limit stops however many calls make it (#673)") {
    CHECK(helpers::raised(R"(
        const f = fn(comptime n: usize): usize { _ = f(n + 1); return f(n + 1); };
        pub const main = fn(): i32 { return @intCast(f(0)); };
    )",
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

TEST_CASE("An impl bound expression doesn't read as a parameter (#674)") {
    CHECK(helpers::compile_and_run(R"(
        const use = fn(x: impl (~0)): void {};
        pub const main = fn(): i32 { return 2; };
    )") == 2);
}

TEST_CASE("@bitCast of an untyped integer needs a target with a bit layout (#675)") {
    CHECK(helpers::raised("const word: enum { b } = @bitCast(0);", sema::error::TYPE_MISMATCH));
    CHECK(helpers::raised("const word: struct { a: i32 } = @bitCast(0);",
                          sema::error::TYPE_MISMATCH));
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const p: packed struct { a: i32 } = @bitCast(@as(i32, 7));
            return p.a;
        };
    )") == 7);
}

TEST_CASE("A bit-packed struct constant global keeps its fields' bits (#676)") {
    CHECK(helpers::compile_and_run(R"(
        const P = packed struct { a: i32 };
        const word = P{ .a = 7 };
        pub const main = fn(): i32 { return word.a; };
    )") == 7);
    CHECK(helpers::compile_and_run(R"(
        const P = packed struct { a: u4, b: bool, c: u3 };
        const w = P{ .a = 5, .b = true, .c = 6 };
        pub const main = fn(): i32 { return @as(u8, @bitCast(w)); };
    )") == 213);
    CHECK(helpers::compile_and_run(R"(
        const Q = packed struct { x: u2, y: u6 };
        const P = packed struct { q: Q, f: f32 };
        const w = P{ .q = .{ .x = 3, .y = 1 }, .f = 1.5 };
        pub const main = fn(): i32 {
            return @as(i32, w.q.x) * 10 + @as(i32, w.q.y) + @intFromFloat(w.f * 100.0);
        };
    )") == 181);
    CHECK(helpers::compile_and_run(R"(
        const word: packed struct { a: i32 } = @bitCast(9);
        pub const main = fn(): i32 { return word.a; };
    )") == 9);
}

TEST_CASE("A slice of an anonymous struct or enum resolves its element (#680)") {
    CHECK(helpers::compile_and_run(R"(
        const fill = fn(a: []mut enum { x, y }): void { @memset(a, undefined); };
        const store = fn(a: []mut struct { x: i32 }): i32 {
            a[0] = undefined;
            a[1] = .{ .x = 6 };
            return a[1].x;
        };
        pub const main = fn(): i32 { return 6; };
    )") == 6);

    // A struct's own slice field still needs no layout of what it holds
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: []struct { s: S }, n: i32 };
        pub const main = fn(): i32 { let s: S = .{ .a = undefined, .n = 4 }; return s.n; };
    )") == 4);
}

TEST_CASE("@ptrFromInt takes an integer address (#681)") {
    const auto arg{GENERATE(as<std::string_view>{}, "[_]u64{}", "1.5", "true")};
    CHECK(helpers::raised(fmt::format("pub const main = fn(): i32 {{ let p = "
                                      "@ptrFromInt(^u32, {}); _ = p; return 0; }};",
                                      arg),
                          sema::error::TYPE_MISMATCH));
}

TEST_CASE("A function may be stored into a compile-time local (#682)") {
    CHECK(helpers::compile_and_run(R"(
        const g = fn(): i32 { return 3; };
        const pick = fn(): i32 { comptime { let mut f = g; f = g; _ = f; } return g(); };
        pub const main = fn(): i32 { return pick(); };
    )") == 3);
}

TEST_CASE("A type read as a compile-time value is a diagnostic (#687)") {
    CHECK(helpers::raised("const f = fn(): i32 { return @call(i32, f, .{}); };",
                          sema::error::COMPTIME_EVALUATION_FAILED));
}

TEST_CASE("An array of an anonymous struct, union or enum resolves its element (#688)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let a = [_]union(enum) { b: void, c: i32 }{ .{ .c = 3 }, .{ .b = {} } };
            let e: [2]enum { x, y } = undefined;
            _ = e;
            return a[0].c;
        };
    )") == 3);
}

TEST_CASE("A function can't write a comptime let mut (#689)") {
    CHECK(helpers::raised(R"(
        const f = fn(): i32 {
            comptime let mut n = 0;
            const g = fn(): void { n = 1; };
            _ = g;
            return 0;
        };
    )",
                          sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE));
}

TEST_CASE("A function literal in a labeled block is declared once (#690)") {
    CHECK(helpers::compile_and_run(R"(
        const add = blk: {
            let k = 2;
            break :blk fn(x: i32): i32 { return k + x; };
        };
        const odd = blk: {
            let k = 0;
            fn(x: i32): i32 { return k + x; }
        };
        pub const main = fn(): i32 { return add(3); };
    )") == 5);
}

TEST_CASE("A wide compile-time integer interns in linear time (#693)") {
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const folded = @max(0, 1 << 140) > 1 << 0x336761;
            return if (folded) 1 else 7;
        };
    )") == 7);
}

TEST_CASE("Compile-time memory stores only what's written to it (#694)") {
    // Undefined memory costs nothing, and each store touches only its element
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const sq = comptime blk: {
                let mut acc: [4294967296]mut u32 = undefined;
                for (0..200) |i| { acc[i] = @intCast(i * i); }
                break :blk acc[7] + acc[3];
            };
            return @intCast(sq);
        };
    )") == 58);
    CHECK(helpers::compile_and_run(R"(
        const P = struct { a: i32, b: [3]i32 };
        const U = union(enum) { x: i32, y: [2]i32 };
        pub const main = fn(): i32 {
            const v = comptime blk: {
                let mut p: [2]P = undefined;
                p[1].b[2] = 5;
                p[1].a = 2;
                p[0] = .{ .a = 1, .b = .{ 0, 0, 0 } };
                break :blk p;
            };
            const w = comptime blk: {
                let mut u: [2]U = undefined;
                u[0] = .{ .y = .{ 1, 2 } };
                u[0].y[1] = 7;
                break :blk u[0].y[1];
            };
            return v[1].b[2] * 10 + v[1].a + v[0].a + w * 10;
        };
    )") == 123);

    // Reading a huge one whole would make it one constant of every element
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            const sq = comptime blk: {
                let mut acc: [4294967296]mut u32 = undefined;
                acc[3] = 9;
                break :blk acc;
            };
            return @intCast(sq[3]);
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            const sq = comptime blk: {
                let mut acc: [1000][4]mut u32 = undefined;
                acc[3][1] = 9;
                break :blk acc[3][1];
            };
            return @intCast(sq);
        };
    )") == 9);
}

TEST_CASE("An unrolled for over a type is a diagnostic (#695)") {
    CHECK(helpers::raised("const f = fn(): void { unroll for (i32) |v| { _ = v; } };",
                          sema::error::TYPE_USED_AS_VALUE));
}

TEST_CASE("An impl of a type's member doesn't recurse forever (#696)") {
    CHECK(helpers::raised("const C = struct {};\nimpl C.N {}", sema::error::UNDECLARED_IDENTIFIER));
    CHECK(helpers::compile_and_run(R"(
        const F = interface { const f = fn(&self): i32; };
        const C = struct { x: i32, pub const N = struct {}; };
        impl F for C { pub const f = fn(&self): i32 { return self.x; }; }
        impl C.N {}
        pub const main = fn(): i32 { let c = C{ .x = 4 }; return c.f(); };
    )") == 4);
}

TEST_CASE("A & pattern matches through a reference and a ^ pattern through a pointer (#697)") {
    // Through a reference scrutinee, which every pattern already looks through
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32 };
        const pick = fn(r: &S): i32 { return match (r) { &.{ .a = 5 } => 1, _ => 2 }; };
        pub const main = fn(): i32 { let s = S{ .a = 5 }; return pick(&s) * 10 + pick(&S{ .a = 6 }); };
    )") == 12);

    // Through a pointer, which no other pattern looks through
    CHECK(helpers::compile_and_run(R"(
        const O = union(enum) { some: i32, none: void };
        const S = struct { p: ^i32, o: ^O };
        const pick = fn(s: S): i32 {
            return match (s) {
                .{ .p = ^(1..=3), .o = ^.some(|x|) } => x,
                .{ .p = ^4, .o = ^_ } => 40,
                .{ .p = ^_, .o = ^.none } => 50,
                _ => 60,
            };
        };
        pub const main = fn(): i32 {
            let mut v: i32 = 2;
            let mut o = O{ .some = 8 };
            return pick(.{ .p = ^v, .o = ^o });
        };
    )") == 8);

    // `^mut` writes through a mutable pointer
    CHECK(helpers::compile_and_run(R"(
        const S = struct { p: ^mut i32 };
        const bump = fn(s: S): void { match (s) { .{ .p = ^mut |&mut x| } => { x += 5; }, } };
        pub const main = fn(): i32 { let mut v: i32 = 2; bump(.{ .p = ^mut v }); return v; };
    )") == 7);

    // A compile-time reference
    CHECK(helpers::compile_and_run(R"(
        const S = struct { a: i32 };
        const v = S{ .a = 5 };
        const k = match (&v) { &.{ .a = 5 } => 3, _ => 4 };
        pub const main = fn(): i32 { return k; };
    )") == 3);

    CHECK(helpers::raised(
        "const pick = fn(n: i32): i32 { return match (n) { 1 => 10, &mut _ => 9 }; };",
        sema::error::ILLEGAL_MATCH_PATTERN));
    CHECK(helpers::raised(R"(
        const S = struct { a: i32 };
        const pick = fn(r: &S): i32 { return match (r) { &mut .{ .a = 5 } => 1, _ => 2 }; };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
    CHECK(helpers::raised(R"(
        const S = struct { p: ^i32 };
        const bump = fn(s: S): void { match (s) { .{ .p = ^|&mut x| } => { x += 5; }, } };
    )",
                          sema::error::ASSIGNMENT_TO_CONST));
    CHECK(helpers::raised(R"(
        const S = struct { p: ^i32 };
        const pick = fn(s: S): i32 { return match (s) { .{ .p = ^(1..=3) } => 1 }; };
    )",
                          sema::error::MISSING_FIELD));

    // Each operator matches through what it takes: `&` a reference, `^` a pointer
    CHECK(helpers::raised(R"(
        const S = struct { p: ^i32 };
        const pick = fn(s: S): i32 { return match (s) { .{ .p = &_ } => 1 }; };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
    CHECK(helpers::raised(R"(
        const S = struct { a: i32 };
        const pick = fn(r: &S): i32 { return match (r) { ^.{ .a = 5 } => 1, _ => 2 }; };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("Every address of a module constant is its global's (#700)") {
    CHECK(helpers::compile_and_run(R"(
        const G: i32 = 4;
        pub const main = fn(): i32 { const p: ^i32 = ^G; return if (p == ^G) 1 else 2; };
    )") == 1);
    CHECK(helpers::compile_and_run(R"(
        const G: i32 = 4;
        const S = struct { p: ^i32 };
        const pick = fn(s: S): i32 { return match (s) { .{ .p = ^G } => 3, _ => 5 }; };
        pub const main = fn(): i32 {
            let local: i32 = 4;
            return pick(.{ .p = ^G }) + pick(.{ .p = ^local });
        };
    )") == 8);
}

TEST_CASE("A slice of a type holding the slicing one by value is no cycle (#685)") {
    CHECK(helpers::compile_and_run(R"(
        const A = struct { b: []B };
        const B = struct { x: A };
        pub const main = fn(): i32 { let b: B = undefined; _ = b; return 3; };
    )") == 3);
    CHECK(helpers::raised(R"(
        const A = struct { b: B };
        const B = struct { x: A };
        pub const main = fn(): i32 { let b: B = undefined; _ = b; return 3; };
    )",
                          sema::error::CYCLIC_DEPENDENCY));
}

TEST_CASE("A field store to an undefined @This() in a type constructor folds (#701)") {
    CHECK(helpers::compile_and_run(R"(
        const List = fn(comptime T: type): type {
            return struct {
                items: []T,
                n: T,
                pub const init = fn(): @This() {
                    let mut self: @This() = undefined;
                    self.items = &.{ 4, 5 };
                    self.n = 2;
                    return self;
                };
            };
        };
        pub const main = fn(): i32 { const l = List(i32).init(); return l.items[1] + l.n; };
    )") == 7);
}

TEST_CASE("A method call numbers its arguments from the first one written (#702)") {
    CHECK(helpers::type_check_diags(R"(
        const S = struct { v: i32, pub const get = fn(self, k: i32): i32 { return self.v + k; }; };
        pub const main = fn(): i32 { const s: S = .{ .v = 1 }; return s.get(true); };
    )")
              .message_contains("Argument 1 of type 'bool'"));

    // A generic method, whose receiver its binding also skips
    const auto generic{helpers::type_check_diags(R"(
        const S = struct {
            v: i32,
            pub const put = fn(self, comptime T: type, k: T): i32 { return self.v + @intCast(i32, k); };
            pub const two = fn(self, a: i32, b: auto): i32 { _ = b; return self.v + a; };
        };
        pub const main = fn(): i32 {
            const s: S = .{ .v = 1 };
            return s.put(u8, true) + s.two(true, 1) + s.two(1);
        };
    )")};
    CHECK(generic.message_contains("Argument 2 of type 'bool' is not assignable to parameter type "
                                   "'u8' in call to 'S.put'"));
    CHECK(generic.message_contains("Argument 1 of type 'bool' is not assignable to parameter type "
                                   "'i32' in call to 'S.two'"));
    CHECK(generic.message_contains("Expected 2 arguments, found 1"));
}

TEST_CASE("A type constructor's method is named by its type in diagnostics (#703)") {
    const auto diags{helpers::type_check_diags(R"(
        const Box = fn(comptime T: type): type {
            return struct { v: T, pub const init = fn(w: T): @This() { return .{ .v = w }; }; };
        };
        pub const main = fn(): i32 { return Box(i32).init(true).v; };
    )")};
    CHECK(diags.message_contains("in call to 'Box(i32).init'"));
    CHECK_FALSE(diags.message_contains("Box__"));
}

TEST_CASE("A mismatched argument for an imported generic's auto parameter is reported (#705)") {
    CHECK(helpers::raised(
        R"(
        import lib;
        pub const main = fn(): i32 { lib.free(0); return 0; };
    )",
        sema::error::TYPE_MISMATCH,
        {helpers::mock_file{
            "lib.gh", "pub const free = fn(mem: []mut auto): void { _ = mem; };", "lib"}}));
}

TEST_CASE("Comparing a float with a very wide comptime_int finishes (#706)") {
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { const f = 0.5 > 1 << 0x336761; return if (f) 1 else 2; };",
        sema::error::LITERAL_OUT_OF_RANGE));
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 { return if (0.5 < 1 << 200) 4 else 6; };
    )") == 4);
}

TEST_CASE("A compile-time @memset too large to run is reported (#712)") {
    CHECK(helpers::raised(R"(
        const S = struct { a: i32, b: [2147483647]u8 };
        const t = fn(): i32 {
            let mut a: [15]mut S = undefined;
            @memset(a[0..], undefined);
            return a[0].a;
        };
        const x = t();
        pub const main = fn(): i32 { return x; };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::compile_and_run(R"(
        const t = fn(): i32 {
            let mut a: [4]mut u32 = undefined;
            @memset(a[0..], 1);
            return @intCast(i32, a[3] & 0xff);
        };
        const x = t();
        pub const main = fn(): i32 { return x; };
    )") == 1);
}

TEST_CASE("An impl Fn bound may name an earlier parameter's type (#746)") {
    CHECK(helpers::compile_and_run(R"(
        const pick = fn(comptime T: type, a: T, b: T, less: impl Fn(lhs: T, rhs: T): bool): T {
            return if (less(a, b)) a else b;
        };
        pub const main = fn(): i32 { return pick(i32, 4, 9, fn(l: i32, r: i32): bool { return l < r; }); };
    )") == 4);
    CHECK(helpers::raised(R"(
        const pick = fn(comptime T: type, a: T, less: impl Fn(x: T): bool): T { return a; };
        pub const main = fn(): i32 { return pick(i32, 4, fn(l: u8): bool { return l < 9; }); };
    )",
                          sema::error::UNSATISFIED_BOUND));
}

TEST_CASE("A struct written in a generic's body is one type per captured value (#747)") {
    CHECK(helpers::compile_and_run(R"(
        const k = fn(comptime T: type): usize { return struct { const n = @sizeOf(T); }.n; };
        pub const main = fn(): i32 { return @intCast(k(u32) * 10 + k(u8)); };
    )") == 41);
    CHECK(helpers::compile_and_run(R"(
        const asc = fn(comptime T: type): fn(a: T, b: T): bool {
            return struct { const inner = fn(a: T, b: T): bool { return a < b; }; }.inner;
        };
        pub const main = fn(): i32 { return if (asc(i32)(1, 2)) 7 else 0; };
    )") == 7);
    // Through a `const`, each instance still gets a type, and a static, of its own
    CHECK(helpers::compile_and_run(R"(
        const k = fn(comptime T: type, v: T): T {
            const S = struct { let mut last: T = undefined; };
            S.last = v;
            return S.last;
        };
        pub const main = fn(): i32 { return @intCast(k(u8, 2)) + k(i32, 40); };
    )") == 42);
}

TEST_CASE("A positional `.name` entry in `.{ ... }` is a value, not a field (#748)") {
    CHECK(helpers::compile_and_run(R"(
        const C = enum { red, green };
        pub const main = fn(): i32 { const xs: [2]C = .{ .red, .green }; return if (xs[1] == .green) 5 else 0; };
    )") == 5);
    CHECK(helpers::compile_and_run(R"(
        const O = union(enum) { none: void, some: i32 };
        pub const main = fn(): i32 {
            const xs: [2]O = .{ .none, .{ .some = 4 } };
            return match (xs) { .{ .none, .some(|v|) } => v, .{ .none, _ } => 9, _ => 0 };
        };
    )") == 4);
}

TEST_CASE("A qualified variant with no payload is a pattern (#749)") {
    CHECK(helpers::compile_and_run(R"(
        const U = union(enum) { none: void, some: i32 };
        pub const main = fn(): i32 {
            const a: U = .none;
            const b: U = .{ .some = 8 };
            const f = fn(o: U): i32 { return match (o) { U.none => 3, U.some(|v|) => v }; };
            return f(a) * 10 + f(b);
        };
    )") == 38);
    CHECK(helpers::raised(R"(
        const U = union(enum) { none: void, some: i32 };
        const V = union(enum) { none: void };
        pub const main = fn(): i32 { const o: U = .none; return match (o) { V.none => 3, _ => 1 }; };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("@llvmIntrinsic rejects a type with no size (#739)") {
    CHECK(helpers::raised(R"(
        pub const f = fn(a: @Vector(2, f64)): u32 {
            return @bitCast(@llvmIntrinsic("llvm.x86.sse2.movmsk.pd", u0, a));
        };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::INVALID_LLVM_INTRINSIC));
    CHECK(helpers::raised(R"(
        pub const f = fn(): void {
            const z: u0 = 0;
            _ = @llvmIntrinsic("llvm.x86.sse2.movmsk.pd", i32, z);
        };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::INVALID_LLVM_INTRINSIC));
}

TEST_CASE("A range pattern with a type for an end is reported (#740)") {
    CHECK(helpers::raised(R"(
        const f = fn(x: i8): i32 { return match (x) { ..u128 => 1, 0 => 2, 1.. => 3 }; };
        pub const main = fn(): i32 { return f(0); };
    )",
                          sema::error::ILLEGAL_MATCH_PATTERN));
}

TEST_CASE("A recursion past the instance limit stops making new instances (#741)") {
    // Two different steps reach every combination of them before any chain hits the limit
    const auto two{helpers::type_check_diags(R"(
        const g = fn(comptime x: i64): i64 { return g(x - 128) + g(x - 7); };
        pub const main = fn(): i32 { return @intCast(g(0)); };
    )")};
    REQUIRE_FALSE(two.codes.empty());
    CHECK(std::ranges::all_of(two.codes, [](sema::error code) {
        return code == sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED;
    }));

    // Three steps make millions of combinations, so the generic's own budget stops it
    const auto three{helpers::type_check_diags(R"(
        const g = fn(comptime x: i64): i64 { return g(x - 128) + g(x - 7) + g(x - 3); };
        pub const main = fn(): i32 { return @intCast(g(0)); };
    )")};
    CHECK(three.message_contains("made more than 4096 instances of itself"));

    // A recursion that ends stays well inside the budget
    CHECK(helpers::compile_and_run(R"(
        const fib = fn(comptime n: i64): i64 {
            if comptime (n < 2) return n;
            return fib(n - 1) + fib(n - 2);
        };
        pub const main = fn(): i32 { return @intCast(fib(20) % 200); };
    )") == 6'765 % 200);
}

TEST_CASE("A slice field of a compile-time `let mut` reads its len (#742)") {
    CHECK(helpers::compile_and_run(R"(
        const S = struct { buf: []u8, i: usize };
        const n = blk: {
            let mut s: S = .{ .buf = "abc", .i = 0 };
            break :blk s.buf.len;
        };
        pub const main = fn(): i32 { return @intCast(n); };
    )") == 3);
}

TEST_CASE("A pack in a generic's signature is read by length and element type (#734)") {
    CHECK(helpers::compile_and_run(R"(
        const f = fn(rest...): [rest.len]i32 { return undefined; };
        pub const main = fn(): i32 { const a = f(1, 2, 3); return @intCast(a.len); };
    )") == 3);
    CHECK(helpers::compile_and_run(R"(
        const f = fn(rest...): @TypeOf(rest[0]) { return rest[0]; };
        pub const main = fn(): i32 { return f(4, 2); };
    )") == 4);
    CHECK(helpers::compile_and_run(R"(
        const f = fn(comptime rest...): [rest.len]i32 { return undefined; };
        pub const main = fn(): i32 { const a = f(1, 2); return @intCast(a.len); };
    )") == 2);
    // The pack itself isn't a type
    CHECK(helpers::raised(R"(
        const f = fn(rest...): rest { return 0; };
        pub const main = fn(): i32 { return f(1, 2); };
    )",
                          sema::error::PACK_USE_OUT_OF_POSITION));
}

TEST_CASE("A dyn method whose types read a parameter's value is reported (#735)") {
    CHECK(helpers::raised(R"(
        const Src = interface { pub const zip = fn(&self, n: self): i32; };
        const use = fn(a: &dyn Src, b: i32): i32 { return a.zip(b); };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
    CHECK(helpers::raised(R"(
        const Src = interface {
            Item: type;
            pub const zip = fn(&self, other: &dyn Src(Item = self)): Item;
        };
        const use = fn(a: &dyn Src(Item = i32), b: &dyn Src(Item = i32)): i32 { return a.zip(b); };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::TYPE_CAPTURES_RUNTIME_VALUE));
}

TEST_CASE("@memset over a type whose field failed reports only the field (#736)") {
    const auto runtime{helpers::type_check_diags(R"(
        const S = struct { a: i32, b: ..i32 };
        const t = fn(a: []mut S): void { @memset(a, undefined); };
        pub const main = fn(): i32 { return 0; };
    )")};
    CHECK(runtime.codes == std::vector{sema::error::TYPE_MISMATCH});
    const auto comptime_fill{helpers::type_check_diags(R"(
        const S = struct { a: i32, b: ..i32 };
        const t = fn(): i32 { let mut a: [2]mut S = undefined; @memset(a[0..], 1); return 0; };
        const x = t();
        pub const main = fn(): i32 { return x; };
    )")};
    CHECK(comptime_fill.codes == std::vector{sema::error::TYPE_MISMATCH});
}

TEST_CASE("An interface method may not share another member's name (#726)") {
    // The method returning its own name's associated type used to recurse without end
    CHECK(helpers::raised(R"(
        const Get = interface { Out: type; const Out = fn(): Out; };
        const S = struct { x: u32 };
        impl Get for S {}
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::IDENTIFIER_REDECLARATION));
    CHECK(helpers::raised(R"(
        const Get = interface { const f = fn(): i32; const f = fn(): i32; };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::IDENTIFIER_REDECLARATION));
    CHECK(helpers::raised(R"(
        const Get = interface { const N: i32; const N = fn(): i32; };
        pub const main = fn(): i32 { return 0; };
    )",
                          sema::error::IDENTIFIER_REDECLARATION));
}

TEST_CASE("A closure returning comptime_int that captures runtime values is reported (#720)") {
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 100;
            let get = fn(): comptime_int { return n; };
            return get();
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 100;
            let outer = fn(): i32 {
                let inner = fn(): comptime_int { return n; };
                return inner();
            };
            return outer();
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::raised(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 100;
            let a = fn(): i32 {
                let b = fn(): i32 {
                    let c = fn(): comptime_int { return n; };
                    return c();
                };
                return b();
            };
            return a();
        };
    )",
                          sema::error::COMPTIME_EVALUATION_FAILED));
    CHECK(helpers::compile_and_run(R"(
        pub const main = fn(): i32 {
            let mut n: i32 = 7;
            let get = fn(): i32 { return n; };
            return get();
        };
    )") == 7);
}

} // namespace ghoti::tests
