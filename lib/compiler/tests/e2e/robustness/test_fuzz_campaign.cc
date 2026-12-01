#include <catch2/catch_test_macros.hpp>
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
    for (const auto* arg : {"@TypeOf(main)", "main", "i32"}) {
        CHECK(helpers::raised(
            fmt::format("pub const main = fn(): i32 {{ let a = @embed({}); _ = a; return 0; }};",
                        arg),
            sema::error::COMPTIME_EVALUATION_FAILED));
    }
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
                    .ok => |&mut? v| .{ .@"continue" = v },
                    .err => |e| .{ .@"break" = e },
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

} // namespace ghoti::tests
