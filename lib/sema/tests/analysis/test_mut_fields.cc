#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view COUNTER{"const Counter = struct { mut hits: u32, name: u8 };\n"};

auto rejects(std::string_view body, error code, usize line, usize column) -> void {
    helpers::expect_diagnostics(std::string{COUNTER} + std::string{body},
                                sema::diagnostic{code, std::pair{line, column}});
}

} // namespace

TEST_CASE("A `mut` field is written through an immutable binding, a reference and a pointer") {
    helpers::expect_accepted(R"(
const Counter = struct {
    mut hits: u32,
    pub mut seen: [2]u8,
    name: u8,
    pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
    pub const slot = fn(&self): &mut u32 { return &mut self.hits; };
};
const Outer = struct { inner: Counter };
let GLOBAL: Counter = .{ .hits = 0, .seen = .{ 0, 0 }, .name = 0 };
pub const main = fn(): i32 {
    let c: Counter = .{ .hits = 0, .seen = .{ 0, 0 }, .name = 0 };
    c.hits = 1;
    c.seen[1] = 2;
    *c.slot() += 1;
    let r: &Counter = &c;
    r.hits += 1;
    let p: ^Counter = ^c;
    p.hits += 1;
    let raw: ^mut u32 = ^mut c.hits;
    *raw += 1;
    let o: Outer = .{ .inner = .{ .hits = 0, .seen = .{ 0, 0 }, .name = 0 } };
    o.inner.hits = 3;
    GLOBAL.hits += 1;
    match (r) {
        &.{ .hits = |&mut h|, .seen = _, .name = _ } => { *h += 1; },
    }
    return @intCast(i32, c.hit() + GLOBAL.hit());
};
)");
}

TEST_CASE("Only the `mut` field is written through an immutable binding") {
    rejects(
        "pub const main = fn(): void { let c: Counter = .{ .hits = 0, .name = 0 }; c.name = 1; };",
        error::ASSIGNMENT_TO_CONST,
        1,
        75);
    rejects("let G: Counter = .{ .hits = 0, .name = 0 };\n"
            "pub const main = fn(): void { G.name = 1; };",
            error::ASSIGNMENT_TO_CONST,
            2,
            31);
    rejects("pub const main = fn(): void {\n"
            "    let c: Counter = .{ .hits = 0, .name = 0 };\n"
            "    let f = fn(): void |&c| { c.hits = 1; c.name = 1; };\n"
            "    f();\n"
            "};",
            error::ASSIGNMENT_TO_CONST,
            3,
            43);
    rejects("const f = fn(c: &Counter): &mut u8 { return &mut c.name; };",
            error::ASSIGNMENT_TO_CONST,
            1,
            44);
}

TEST_CASE("A `const` can't hold a `mut` field, at module level or in a body") {
    rejects("const K: Counter = .{ .hits = 0, .name = 0 };\n"
            "pub const main = fn(): u8 { return K.name; };",
            error::CONST_HOLDS_MUTABLE_FIELD,
            1,
            0);
    rejects("pub const main = fn(): void { const k: Counter = .{ .hits = 0, .name = 0 }; _ = k; };",
            error::CONST_HOLDS_MUTABLE_FIELD,
            1,
            30);
    rejects("const Outer = struct { inner: [2]Counter };\n"
            "const K: Outer = .{ .inner = .{ .{ .hits = 0, .name = 0 }, .{ .hits = 0, .name = 0 } "
            "} };\n"
            "pub const main = fn(): u8 { return K.inner[0].name; };",
            error::CONST_HOLDS_MUTABLE_FIELD,
            2,
            0);
}

TEST_CASE("A struct with a `mut` field is move-only, and so is what holds one") {
    rejects("pub const main = fn(): void { let c: Counter = .{ .hits = 0, .name = 0 }; let d = c; "
            "_ = d; };",
            error::MOVE_ONLY_COPY,
            1,
            74);
    rejects("const take = fn(c: Counter): void { _ = c; };\n"
            "pub const main = fn(): void { let c: Counter = .{ .hits = 0, .name = 0 }; take(c); };",
            error::MOVE_ONLY_COPY,
            2,
            78);
    rejects("const Outer = struct { inner: Counter };\n"
            "pub const main = fn(): void {\n"
            "    let o: Outer = .{ .inner = .{ .hits = 0, .name = 0 } };\n"
            "    let f = fn(): u32 { return o.inner.hits; };\n"
            "    _ = f;\n"
            "};",
            error::MOVE_ONLY_COPY,
            4,
            12);
    helpers::expect_accepted(R"(
const Counter = struct { mut hits: u32, name: u8 };
const take = fn(c: Counter): u32 { return c.hits; };
pub const main = fn(): i32 {
    let c: Counter = .{ .hits = 0, .name = 0 };
    let f = fn(): u32 |&c| { c.hits += 1; return c.hits; };
    _ = f();
    return @intCast(i32, take(move c));
};
)");
}

TEST_CASE("A `mut` field keeps its struct from being `Sync` unless an impl says it is") {
    helpers::expect_accepted(R"(
const Counter = struct { mut hits: u32, name: u8 };
const Outer = struct { inner: Counter };
const Locked = struct { mut data: u32 };
impl builtin.Sync for Locked {}
comptime {
    @assert(!@implements(Counter, builtin.Sync));
    @assert(!@implements(Outer, builtin.Sync));
    @assert(!@implements([2]Counter, builtin.Sync));
    @assert(@implements(Counter, builtin.Send));
    @assert(@implements(Counter, builtin.Owned));
    @assert(@implements(Locked, builtin.Sync));
    @assert(@implements(struct { l: Locked }, builtin.Sync));
}
pub const main = fn(): i32 { return 0; };
)");
    rejects("const shares = fn(comptime T: type): void where T: builtin.Sync {};\n"
            "pub const main = fn(): void { shares(Counter); };",
            error::UNMET_BOUND,
            2,
            36);
}

TEST_CASE("A bit-packed struct has no `mut` field") {
    helpers::expect_diagnostics(
        "const P = packed struct { mut a: u4, b: u4 };\n"
        "pub const main = fn(): void { let p: P = .{ .a = 1, .b = 2 }; _ = p; };",
        sema::diagnostic{error::ILLEGAL_MUTABLE_FIELD, std::pair{0UZ, 33UZ}});
    helpers::expect_accepted(R"(
const E = extern struct { mut a: u32, b: u32 };
pub const main = fn(): i32 { let e: E = .{ .a = 1, .b = 2 }; e.a = 3; return @intCast(i32, e.a); };
)");
}

TEST_CASE("A `mut` field is written at compile time, through its binding and through `&self`") {
    helpers::expect_accepted(R"(
const Counter = struct {
    mut hits: u32,
    name: u8,
    pub const hit = fn(&self): u32 { self.hits += 1; return self.hits; };
};
const run = fn(): u32 {
    let c: Counter = .{ .hits = 0, .name = 0 };
    _ = c.hit();
    c.hits += 5;
    return c.hit();
};
comptime { @assert(run() == 7); }
pub const main = fn(): i32 { return 0; };
)");
    rejects("const run = fn(): u32 { let c: Counter = .{ .hits = 0, .name = 0 }; c.name = 3; "
            "return c.hits; };\n"
            "const RAN = run();\n"
            "pub const main = fn(): u32 { return RAN; };",
            error::ASSIGNMENT_TO_CONST,
            1,
            69);
}

TEST_CASE("A global that holds a `mut` field isn't known at compile time") {
    rejects("let G: Counter = .{ .hits = 0, .name = 0 };\n"
            "const SEEN = G.hits;\n"
            "pub const main = fn(): u32 { return SEEN; };",
            error::COMPTIME_EVALUATION_FAILED,
            2,
            13);
}

TEST_CASE("Reflection reports a `mut` field and `@Struct` builds one") {
    helpers::expect_accepted(R"(
const Counter = struct { mut hits: u32, name: u8 };
const Built = @Struct(.{
    .layout = .@"auto",
    .fields = &.{
        .{ .name = "hits", .@"type" = u32, .is_mut = true },
        .{ .name = "name", .@"type" = u8 },
    },
});
comptime {
    const fields = @typeInfo(Counter).@"struct".fields;
    @assert(fields[0].is_mut and !fields[1].is_mut);
    const built = @typeInfo(Built).@"struct".fields;
    @assert(built[0].is_mut and !built[1].is_mut);
    @assert(!@implements(Built, builtin.Sync));
}
pub const main = fn(): i32 {
    let b: Built = .{ .hits = 1, .name = 2 };
    b.hits += 1;
    return @intCast(i32, b.hits);
};
)");
    helpers::expect_diagnostics(
        "const Bad = @Struct(.{ .layout = .@\"packed\", .fields = &.{ .{ .name = \"a\", "
        ".@\"type\" = u8, .is_mut = true } } });\n"
        "pub const main = fn(): void { let b: Bad = undefined; _ = b; };",
        sema::diagnostic{error::ILLEGAL_MUTABLE_FIELD, std::pair{0UZ, 19UZ}});
}

} // namespace ghoti::tests
