#include <catch2/catch_test_macros.hpp>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("A `mut` field of a local, a global and a nested global is written through `&self`") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            mut hits: u32,
            name: u8,
            pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
        };
        const Outer = struct { inner: Counter, tag: u8 };
        let GLOBAL: Counter = .{ .hits = 10, .name = 1 };
        let NESTED: Outer = .{ .inner = .{ .hits = 100, .name = 2 }, .tag = 3 };
        let TABLE: [2]Counter = .{ .{ .hits = 1, .name = 0 }, .{ .hits = 2, .name = 0 } };
        pub const main = fn(): i32 {
            let c: Counter = .{ .hits = 0, .name = 0 };
            _ = c.hit();
            c.hits += 5;
            if (c.hit() != 7) { return 1; }
            if (GLOBAL.hit() != 11 or GLOBAL.hit() != 12 or GLOBAL.name != 1) { return 2; }
            if (NESTED.inner.hit() != 101 or NESTED.inner.hits != 101 or NESTED.tag != 3) { return 3; }
            let mut total: u32 = 0;
            for (TABLE) |&entry| { total += entry.hit(); }
            if (total != 5 or TABLE[0].hits != 2 or TABLE[1].hits != 3) { return 4; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A reference, a slice and a closure reach the `mut` field of the value they borrow") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            mut hits: u32,
            name: u8,
            pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
        };
        let SHARED: []Counter = &.{ .{ .hits = 1, .name = 0 }, .{ .hits = 2, .name = 0 } };
        let BORROWED: &Counter = &Counter{ .hits = 5, .name = 0 };
        const bump = fn(c: &Counter): u32 { return c.hit(); };
        pub const main = fn(): i32 {
            if (SHARED[1].hit() != 3 or SHARED[1].hits != 3) { return 1; }
            if (BORROWED.hit() != 6 or BORROWED.hit() != 7) { return 2; }
            let c: Counter = .{ .hits = 0, .name = 0 };
            let step = fn(): u32 |&c| { return bump(&c); };
            if (step() != 1 or step() != 2 or c.hits != 2) { return 3; }
            let fresh: &Counter = &Counter{ .hits = 7, .name = 0 };
            if (fresh.hit() != 8) { return 4; }
            match (fresh) {
                &.{ .hits = |&mut h|, .name = _ } => { *h += 10; },
            }
            if (fresh.hits != 18) { return 5; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A literal holding a `mut` field is built again each time its code runs") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            mut hits: u32,
            pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
        };
        const once = fn(): u32 {
            let r: &Counter = &Counter{ .hits = 0 };
            let xs: []Counter = &.{ .{ .hits = 10 } };
            return r.hit() + xs[0].hit();
        };
        pub const main = fn(): i32 {
            if (once() != 12 or once() != 12) { return 1; }
            return 0;
        };
    )") == 0);
}

TEST_CASE("A `mut` field's writes agree between run time and compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct {
            mut hits: u32,
            name: u8,
            pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
        };
        const run = fn(): u32 {
            let c: Counter = .{ .hits = 0, .name = 0 };
            _ = c.hit();
            c.hits += 5;
            let r: &Counter = &c;
            r.hits *= 2;
            return c.hit();
        };
        const RAN = run();
        pub const main = fn(): i32 {
            if (RAN != 13 or run() != 13) { return 1; }
            return 0;
        };
    )") == 0);
}

} // namespace ghoti::tests
