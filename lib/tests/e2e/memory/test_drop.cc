#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Each `Tag` adds its digit to a log as it is dropped, so the log is the order they went in
constexpr std::string_view LOGGED{R"(
const Drop = builtin.Drop;
let mut LOG: u64 = 0;
const note = fn(id: u64): void { LOG = LOG * 10 + id; };
const Tag = struct { id: u64, pub const peek = fn(&self): u64 { return self.id; }; };
impl Drop for Tag {
    pub const drop = fn(&mut self): void { note(self.id); };
}
const tag = fn(id: u64): Tag { return .{ .id = id }; };
const take = fn(t: Tag): void { note(t.id + 4); };
const Pair = struct { a: Tag, n: u64, b: Tag };
const pair = fn(): Pair { return .{ .a = tag(1), .n = 0, .b = tag(2) }; };
const some = fn(id: u64): builtin.Option(Tag) { return .some(tag(id)); };
const Fault = enum { bad };
const fails = fn(yes: bool): builtin.Result(u64, Fault) { return if (yes) .err(.bad) else .ok(1); };
)"};

// What `body` logs, when its function has returned
[[nodiscard]] auto logs(std::string_view body, u64 expected) -> bool {
    return helpers::compile_and_run(fmt::format(
               "{}{}\npub const main = fn(): i32 {{ run(); return if (LOG == {}) 7 else 1; }};\n",
               LOGGED,
               body,
               expected)) == 7;
}

} // namespace

TEST_CASE("A scope drops its locals last declared first, on every way out") {
    CHECK(logs("const run = fn(): void { let a = tag(1); let b = tag(2); let mut c = tag(3); };",
               321));
    CHECK(logs("const run = fn(): void { let a = tag(1); { let b = tag(2); } note(9); };", 291));
    CHECK(
        logs("const run = fn(): void { let a = tag(1); if (LOG == 0) { return; } note(9); };", 1));
    CHECK(logs(R"(const run = fn(): void {
        for (0..3) |i| {
            let a = tag(1 + i);
            if (i == 0) { continue; }
            let b = tag(7);
            if (i == 1) { break; }
        }
        note(9);
    };)",
               1'729));
    CHECK(logs(R"(const step = fn(): builtin.Result(u64, Fault) {
        let a = tag(1);
        let n = fails(false)?;
        let b = tag(2);
        let m = fails(true)?;
        let c = tag(3);
        return .ok(n + m);
    };
    const run = fn(): void { _ = step(); };)",
               21));
}

TEST_CASE("Drops and defers run in one order") {
    CHECK(logs("const run = fn(): void { let a = tag(1); defer note(5); let b = tag(2); };", 251));
    CHECK(logs(R"(const run = fn(): void {
        let a = tag(1);
        defer { let b = tag(2); note(b.id + 4); }
        let c = tag(3);
    };)",
               3'621));
}

TEST_CASE("A value that was moved is dropped by whoever took it") {
    CHECK(logs("const run = fn(): void { let a = tag(1); let b = tag(2); take(move a); };", 512));
    CHECK(logs("const make = fn(): Tag { let a = tag(1); let b = tag(2); return a; };\n"
               "const run = fn(): void { let c = make(); note(9); };",
               291));
    CHECK(logs("const make = fn(): Tag { let mut a = tag(1); a.id = 3; return a; };\n"
               "const run = fn(): void { let c = make(); note(9); };",
               93));
    CHECK(logs("const run = fn(): void { let a = tag(1); let b = move a; note(9); };", 91));
    CHECK(logs("const run = fn(): void { let p: Pair = .{ .a = tag(1), .n = 0, .b = tag(2) }; };",
               12));
}

TEST_CASE("A value moved on some paths is dropped at the end of its scope on the others") {
    constexpr std::string_view ONE_PATH{R"(const one = fn(yes: bool): void {
        let a = tag(1);
        if (yes) { take(move a); }
        note(9);
    };
    const run = fn(): void { one(true); one(false); };)"};
    CHECK(logs(ONE_PATH, 51'991));
    CHECK(logs(R"(const one = fn(n: u64): void {
        let mut a = tag(1);
        match (n) { 0 => take(move a), 1 => { take(move a); a = tag(2); }, _ => {} }
        note(9);
    };
    const run = fn(): void { one(0); one(1); one(2); };)",
               519'519'291));
    CHECK(logs(R"(const run = fn(): void {
        for (0..3) |i| {
            let a = tag(1 + i);
            if (i == 1) { take(move a); }
        }
    };)",
               1'623));
    CHECK(logs(R"(const run = fn(): void {
        let mut a = tag(1);
        for (0..2) |i| {
            take(move a);
            a = tag(2 + i);
        }
    };)",
               51'623));
}

TEST_CASE("The parts of a value that nothing moved are dropped") {
    CHECK(logs(R"(const run = fn(): void {
        let p: Pair = .{ .a = tag(1), .n = 0, .b = tag(2) };
        take(move p.a);
        note(9);
    };)",
               5'192));
    CHECK(logs(R"(const half = fn(yes: bool): void {
        let p: Pair = .{ .a = tag(1), .n = 0, .b = tag(2) };
        if (yes) { take(move p.b); }
        note(9);
    };
    const run = fn(): void { half(true); half(false); };)",
               6'291'912));
    CHECK(logs(R"(const first = fn(p: Pair): Tag { return p.a; };
    const run = fn(): void {
        let t = first(.{ .a = tag(1), .n = 0, .b = tag(2) });
        note(9);
    };)",
               291));
}

TEST_CASE("Arrays, tuples, options and unions drop what they hold") {
    CHECK(logs("const run = fn(): void { let a: [3]Tag = .{ tag(1), tag(2), tag(3) }; };", 123));
    CHECK(
        logs("const run = fn(): void { let a: struct { Tag, u8, Tag } = .{ tag(1), 0, tag(2) }; };",
             12));
    CHECK(logs("const run = fn(): void { let a: builtin.Option(Tag) = .some(tag(4)); };", 4));
    CHECK(logs("const run = fn(): void { let a: builtin.Option(Tag) = .none; note(9); };", 9));
    CHECK(logs(R"(const Either = union(enum) { left: Tag, right: u8, none: void };
    const run = fn(): void {
        let a: Either = .{ .left = tag(3) };
        let b: Either = .{ .right = 1 };
        let c: Either = .none;
    };)",
               3));
}

TEST_CASE("A type's own drop runs before its fields are dropped") {
    CHECK(logs(R"(const Own = struct { a: Tag, b: Tag };
    impl Drop for Own { pub const drop = fn(&mut self): void { note(self.a.id + self.b.id); }; }
    const run = fn(): void { let o: Own = .{ .a = tag(1), .b = tag(2) }; };)",
               312));
    CHECK(logs(R"(const Box = fn(comptime T: type): type { return struct { v: T }; };
    impl(T: type) Drop for Box(T) { pub const drop = fn(&mut self): void { note(8); }; }
    const run = fn(): void {
        let a: Box(u8) = .{ .v = 1 };
        let b: Box(Tag) = .{ .v = tag(2) };
    };)",
               828));
}

TEST_CASE("What an arm or a loop captures by value is dropped as it ends") {
    CHECK(logs(R"(const run = fn(): void {
        if (some(1)) |t| { note(t.id + 4); }
        note(9);
        let kept = if (some(2)) |t| t else tag(3);
        note(8);
    };)",
               51'982));
}

TEST_CASE("An assignment drops what was there, once its value is worked out") {
    CHECK(logs("const run = fn(): void { let mut a = tag(1); a = tag(2); note(9); };", 192));
    CHECK(logs("const run = fn(): void { let mut a = tag(1); take(move a); a = tag(2); };", 512));
    CHECK(logs("const run = fn(): void { let mut a: Tag = undefined; a = tag(2); note(9); };", 92));
    CHECK(logs("const run = fn(): void { let mut p = pair(); p.a = tag(3); note(9); };", 1'932));
    CHECK(logs("const set = fn(t: &mut Tag): void { t = tag(7); note(9); };\n"
               "const run = fn(): void { let mut a = tag(1); set(&mut a); };",
               197));
    CHECK(
        logs("const run = fn(): void { let mut a: [2]Tag = .{ tag(1), tag(2) }; a[1] = tag(5); };",
             215));
    // Nothing is known of what a raw pointer leads to
    CHECK(logs("const run = fn(): void { let mut a = tag(1); let p = ^mut a; *p = tag(2); };", 2));
    CHECK(logs(R"(const one = fn(yes: bool): void {
        let mut a = tag(1);
        if (yes) { take(move a); }
        a = tag(2);
    };
    const run = fn(): void { one(true); one(false); };)",
               51'212));
}

TEST_CASE("A value nothing names is dropped as its statement ends") {
    CHECK(logs("const run = fn(): void { _ = tag(3); note(9); };", 39));
    CHECK(logs("const run = fn(): void { let a = tag(1); _ = a; note(9); };", 19));
    CHECK(logs("const run = fn(): void { let n = tag(3).peek(); note(n + 6); };", 39));
    CHECK(logs("const run = fn(): void { let t = pair().a; note(9); };", 291));
    CHECK(logs("const run = fn(): void { let n = pair().b.id; note(n + 6); };", 128));
    CHECK(logs("const run = fn(): void { take(some(1)!); _ = some(2)!; note(9); };", 5'129));
}

TEST_CASE("What a condition makes is dropped before its body runs") {
    CHECK(logs("const run = fn(): void { if (tag(3).peek() == 3) { note(9); } };", 39));
    CHECK(logs("const run = fn(): void { match (tag(3).peek()) { 3 => note(9), _ => {} } };", 39));
    CHECK(logs("const run = fn(): void { let mut n: u64 = 1; while (tag(n).peek() < 3) { n += 1; "
               "note(9); } };",
               19'293));
    CHECK(
        logs("const run = fn(): void { if (LOG == 0 and tag(3).peek() == 3) { note(9); } };", 39));
}

TEST_CASE("A failure halfway drops what was already made") {
    constexpr std::string_view CALL{
        "const three = fn(a: Tag, n: u64, b: Tag): void { note(a.id + n + b.id); };\n"
        "const go = fn(yes: bool): builtin.Result(void, Fault) {\n"
        "    three(tag(1), fails(yes)?, tag(2));\n    return .ok({});\n};\n"
        "const run = fn(): void { _ = go(true); note(9); _ = go(false); };"};
    CHECK(logs(CALL, 19'421));
    CHECK(logs(R"(const go = fn(yes: bool): builtin.Result(Pair, Fault) {
        return .ok(.{ .a = tag(1), .n = fails(false)?, .b = second(yes)? });
    };
    const second = fn(yes: bool): builtin.Result(Tag, Fault) {
        return if (yes) .err(.bad) else .ok(tag(2));
    };
    const run = fn(): void { _ = go(true); note(9); _ = go(false); };)",
               1'912));
    CHECK(logs(R"(const go = fn(): builtin.Result(void, Fault) {
        let p: Pair = .{ .a = tag(1), .n = fails(true)?, .b = tag(2) };
        note(p.n);
        return .ok({});
    };
    const run = fn(): void { _ = go(); };)",
               1));
}

TEST_CASE("The parts of a tested value no arm took are dropped as the arm ends") {
    CHECK(logs("const run = fn(): void { if (some(1)) |_| { note(9); } note(8); };", 918));
    CHECK(logs("const run = fn(): void { if (some(1)) |&t| { note(t.id + 4); } note(8); };", 518));
    CHECK(logs(
        "const run = fn(): void { match (pair()) { .{ .a = |x| } => note(x.id + 4) } note(8); };",
        5'128));
    CHECK(logs("const run = fn(): void { let p = pair(); match (move p) { .{ .b = |x| } => "
               "take(move x) } note(8); };",
               6'218));
    CHECK(logs(R"(const Shape = union(enum) { both: Pair, one: Tag, none: void };
    const go = fn(s: Shape): void {
        match (move s) {
            .both(.{ .a = |x| }) => note(x.id + 5),
            .one(|x|) => note(x.id + 5),
            .none => note(7),
        }
    };
    const run = fn(): void { go(.{ .both = pair() }); go(.{ .one = tag(3) }); go(.none); };)",
               612'837));
    CHECK(logs(R"(const Bad = struct { t: Tag };
    const go = fn(yes: bool): builtin.Result(u64, Bad) {
        return if (yes) .err(.{ .t = tag(4) }) else .ok(1);
    };
    const run = fn(): void {
        if (go(true)) |n| { note(n); } else { note(9); }
        if (go(true)) |n| { note(n); } else |e| { note(e.t.id + 1); }
        while (go(true)) |n| { note(n); }
    };)",
               94'544));
}

TEST_CASE("Taking a value apart leaves the rest to its scope") {
    CHECK(logs("const run = fn(): void { let .{ .a = |x|, .b = |y| } = pair(); note(9); };", 921));
    CHECK(logs("const run = fn(): void { let .{ .b = |y| } = pair(); note(9); };", 921));
    CHECK(logs("const run = fn(): void { let .some(|t|) = some(3) else return; note(9); };", 93));
}

TEST_CASE("The memory functions neither drop twice nor leave anything out") {
    CHECK(logs("const run = fn(): void { let mut a = tag(1); let b = builtin.mem_replace(&mut a, "
               "tag(2)); note(9); };",
               912));
    CHECK(logs("const run = fn(): void { let mut a = tag(1); let mut b = tag(2); "
               "builtin.mem_swap(&mut a, &mut b); note(9); };",
               912));
    CHECK(logs("const run = fn(): void { let a = tag(1); builtin.mem_forget(move a); note(9); };",
               9));
    CHECK(logs("const run = fn(): void { let a = tag(1); builtin.drop(move a); note(9); };", 19));
}

} // namespace ghoti::tests
