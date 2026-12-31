#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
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

TEST_CASE("What is returned through a reference is what it held before the drops") {
    constexpr std::string_view CELL{R"(
        const Cell = struct { n: u64, pub const at = fn(&self): &u64 { return &self.n; }; };
        impl Drop for Cell { pub const drop = fn(&mut self): void { self.n = 9; note(self.n); }; }
        const Two = struct { a: u64, b: u64 };
        const cell = fn(n: u64): Cell { return .{ .n = n }; };
    )"};
    const auto                 gives{
        [&](std::string_view fns) { return logs(fmt::format("{}{}", CELL, fns), 94); }};
    CHECK(gives("const f = fn(): u64 { let c = cell(4); return c.at(); };\n"
                "const run = fn(): void { let n = f(); note(n); };"));
    CHECK(gives("const f = fn(): u64 { return cell(4).at(); };\n"
                "const run = fn(): void { let n = f(); note(n); };"));
    CHECK(gives("const f = fn(): builtin.Option(u64) { let c = cell(4); return .some(c.at()); };\n"
                "const run = fn(): void { let n = f().unwrap(); note(n); };"));
    CHECK(gives("const f = fn(): Two { let c = cell(4); return .{ .a = c.at(), .b = 1 }; };\n"
                "const run = fn(): void { let n = f().a; note(n); };"));
    CHECK(gives("const f = fn(yes: bool): builtin.Result(u64, u64) { let c = cell(4); "
                "errdefer note(0); if (yes) return c.at(); return .err(1); };\n"
                "const run = fn(): void { let n = f(true).unwrap(); note(n); };"));
    // At compile time too, where a drop can't log
    CHECK(logs(
        "const Quiet = struct { n: u64, pub const at = fn(&self): &u64 { return &self.n; }; };\n"
        "impl Drop for Quiet { pub const drop = fn(&mut self): void { self.n = 9; }; }\n"
        "const f = fn(comptime n: u64): u64 { let c = Quiet{ .n = n }; return c.at(); };\n"
        "const N = f(4);\nconst run = fn(): void { note(N); };",
        4));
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

TEST_CASE("A closure drops what it captured by `move`, however often it was called") {
    CHECK(logs(
        "const run = fn(): void { let a = tag(1); let f = fn(): u64 |move a| { return a.id; }; "
        "note(f() + 4); note(f() + 5); };",
        561));
    CHECK(logs(
        "const run = fn(): void { let a = tag(1); let _f = fn(): u64 |move a| { return a.id; }; "
        "note(9); };",
        91));
    CHECK(logs(
        "const call = fn(f: auto): void { note(f() + 4); };\n"
        "const run = fn(): void { let a = tag(1); let f = fn(): u64 |move a| { return a.id; }; "
        "call(move f); note(9); };",
        519));
    CHECK(
        logs("const call = fn(f: dyn Fn(): u64): void { note(f() + 4); };\n"
             "const run = fn(): void { let a = tag(1); call(fn(): u64 |move a| { return a.id; }); "
             "note(9); };",
             519));
    CHECK(logs("const run = fn(): void { let a = tag(1); let f = fn(): u64 |&a| { return a.id; }; "
               "note(f() + 4); note(9); };",
               591));
}

TEST_CASE("A generator drops what it holds, wherever it is let go of") {
    constexpr std::string_view COUNT{R"(const count = gen fn(t: Tag): u64 {
        let a = tag(2);
        defer note(5);
        yield t.id + a.id + 4;
        let b = tag(3);
        yield b.id + 5;
    };
)"};
    CHECK(logs(fmt::format("{}const run = fn(): void {{ {{ let _g = count(tag(1)); }} note(9); }};",
                           COUNT),
               19));
    CHECK(logs(fmt::format("{}const run = fn(): void {{ {{ let mut g = count(tag(1)); "
                           "note(g.next()!); }} note(9); }};",
                           COUNT),
               75'219));
    CHECK(logs(fmt::format("{}const run = fn(): void {{ for (count(tag(1))) |n| {{ note(n); }} "
                           "note(9); }};",
                           COUNT),
               7'835'219));
    CHECK(logs(
        fmt::format("{}const run = fn(): void {{ for (count(tag(1))) |n| {{ note(n); break; }} "
                    "note(9); }};",
                    COUNT),
        75'219));
    CHECK(logs(R"(const each = gen fn(): Tag { yield tag(1); yield tag(2); };
    const run = fn(): void { for (each()) |t| { note(t.id + 4); } note(9); };)",
               51'629));
}

TEST_CASE("A future drops what it holds, finished, unstarted or awaited") {
    constexpr std::string_view POLLED{R"(const wake = fn(_: ^mut opaque, _: usize): void {};
    const poll = fn(future: &mut auto): u64 {
        let mut at: u8 = 0;
        let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut at), .wake_fn = wake } };
        return match (future.poll(&mut cx)) { .ready(|n|) => n, .pending => 0 };
    };
    const work = async fn(t: Tag): u64 { let a = tag(2); return t.id + a.id + 4; };
    const outer = async fn(t: Tag): u64 {
        let n = work(move t).await;
        note(n);
        return 8;
    };
)"};
    CHECK(logs(fmt::format("{}const run = fn(): void {{ {{ let _w = work(tag(1)); }} note(9); }};",
                           POLLED),
               19));
    CHECK(logs(fmt::format("{}const run = fn(): void {{ {{ let mut w = work(tag(1)); "
                           "note(poll(&mut w)); }} note(9); }};",
                           POLLED),
               2'179));
    CHECK(logs(fmt::format("{}const run = fn(): void {{ let mut o = outer(tag(1)); "
                           "note(poll(&mut o)); }};",
                           POLLED),
               2'178));
    CHECK(logs(fmt::format("{}const run = fn(): void {{ let mut w = work(tag(1)); "
                           "let mut t = w.take(); note(poll(&mut t)); }};",
                           POLLED),
               217));

    // What a frame gives through a reference is read before it drops, whether it waited or not
    constexpr std::string_view CELL{R"(
        const Cell = struct { n: u64, pub const at = fn(&self): &u64 { return &self.n; }; };
        impl Drop for Cell { pub const drop = fn(&mut self): void { self.n = 9; note(self.n); }; }
        const first = async fn(): u64 { let c = Cell{ .n = 4 }; return c.at(); };
        const second = async fn(): u64 {
            let n = first().await;
            let c = Cell{ .n = n + 1 };
            return c.at();
        };
    )"};
    CHECK(logs(fmt::format("{}{}const run = fn(): void {{ let mut f = first(); "
                           "note(poll(&mut f)); }};",
                           POLLED,
                           CELL),
               94));
    CHECK(logs(fmt::format("{}{}const run = fn(): void {{ let mut f = second(); "
                           "note(poll(&mut f)); }};",
                           POLLED,
                           CELL),
               995));

    // One of the program's own, awaited where it is made and by name
    constexpr std::string_view READY{R"(const Ready = struct {
        t: Tag,
        pub const poll = fn(&mut self, _: &mut builtin.Context): builtin.Poll(u64) {
            return .{ .ready = self.t.id };
        };
        pub const poll_cancel = fn(
            &mut self,
            _: &mut builtin.Context,
        ): builtin.Poll(builtin.Option(u64)) {
            _ = self;
            return .{ .ready = .none };
        };
    };
    impl builtin.Future for Ready { const Output = u64; }
    const both = async fn(): u64 {
        let m = (Ready{ .t = tag(1) }).await;
        note(8);
        let r: Ready = .{ .t = tag(2) };
        let n = r.await;
        note(9);
        return m + n;
    };
)"};
    CHECK(logs(fmt::format("{}{}const run = fn(): void {{ let mut b = both(); "
                           "note(poll(&mut b)); }};",
                           POLLED,
                           READY),
               18'293));
}

TEST_CASE("A future hands its output on once") {
    CHECK(logs(R"(const wake = fn(_: ^mut opaque, _: usize): void {};
    const make = async fn(): Tag { let _a = tag(2); return tag(1); };
    const run = fn(): void {
        let mut at: u8 = 0;
        let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut at), .wake_fn = wake } };
        let mut m = make();
        match (m.poll(&mut cx)) { .ready(|t|) => note(t.id + 4), .pending => {} }
        note(9);
    };)",
               2'519));
}

TEST_CASE("A `for` with `.await` drops each item, and what it never reached") {
    constexpr std::string_view WALKED{R"(const wake = fn(_: ^mut opaque, _: usize): void {};
    const each = async gen fn(): Tag { yield tag(1); yield tag(2); };
    const run = fn(): void {
        let mut at: u8 = 0;
        let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut at), .wake_fn = wake } };
        let mut w = walk();
        _ = w.poll(&mut cx).is_ready();
        note(9);
    };
)"};
    CHECK(logs(fmt::format("{}const walk = async fn(): void {{ for (each()) |t| .await {{ "
                           "note(t.id + 4); }} }};",
                           WALKED),
               51'629));
    CHECK(logs(fmt::format("{}const walk = async fn(): void {{ for (each(), 0..) |_, i| .await {{ "
                           "note(@intCast(u64, i) + 5); }} }};",
                           WALKED),
               51'629));
    CHECK(
        logs(fmt::format(
                 "{}const walk = async fn(): void {{ let all = [_]Tag{{ tag(1), tag(2), "
                 "tag(3) }}; for (move all, each()) |t, _| .await {{ if (t.id == 2) break; }} }};",
                 WALKED),
             112'239));
}

namespace {

// The same, with the log in the values, so that a body logs alike at compile time
constexpr std::string_view EITHER_WAY{R"(
const Drop = builtin.Drop;
const Log = ^mut u64;
const note = fn(log: Log, id: u64): void { *log = *log * 10 + id; };
const Tag = struct { log: Log, id: u64, pub const peek = fn(&self): u64 { return self.id; }; };
impl Drop for Tag { pub const drop = fn(&mut self): void { note(self.log, self.id); }; }
const tag = fn(log: Log, id: u64): Tag { return .{ .log = log, .id = id }; };
const take = fn(t: Tag): void { note(t.log, t.id + 4); };
const Pair = struct { a: Tag, b: Tag };
const pair = fn(log: Log): Pair { return .{ .a = tag(log, 1), .b = tag(log, 2) }; };
const some = fn(log: Log, id: u64): builtin.Option(Tag) { return .some(tag(log, id)); };
const fails = fn(yes: bool): builtin.Option(u64) { return if (yes) .none else .some(1); };
const kept = fn(log: Log): Tag { let a = tag(log, 1); let _b = tag(log, 2); return a; };
const Two = struct { Tag, Tag };
const two = fn(log: Log): Two { return .{ tag(log, 1), tag(log, 2) }; };
const first = fn(log: Log): Tag { return pair(log).a; };
const second = fn(log: Log): builtin.Option(Tag) { return .some(pair(log).b); };
const Own = struct { log: Log, t: Tag, u: Tag };
impl Drop for Own { pub const drop = fn(&mut self): void { note(self.log, 3); }; }
const Keep = struct { pub const wrap = fn(t: Tag): builtin.Option(Tag) { return .some(t); }; };
const Held = struct { t: Tag, u: Tag,
    pub const wrapped = fn(self): builtin.Option(Tag) { return Keep.wrap(self.t); };
};
const Down = struct { log: Log, n: u64, pub const next = fn(&mut self): builtin.Option(Tag) {
    if (self.n == 0) return .none;
    self.n -= 1;
    return .some(tag(self.log, self.n + 1));
}; };
impl builtin.Iterator for Down { const Item = Tag; }
const down = fn(log: Log, n: u64): Down { return .{ .log = log, .n = n }; };
const seen = fn(p: &mut Pair): builtin.Option(&mut Pair) { return .some(p); };
const through = fn(p: &mut Pair): builtin.Option(u64) { let q = seen(p)?; return .some(q.b.id); };
const total = fn(): u64 { let mut log: u64 = 0; run(^mut log); return log; };
)"};

[[nodiscard]] auto logs_either_way(std::string_view body, u64 expected) -> bool {
    return helpers::compile_and_run(fmt::format(
               "{}const run = fn(l: Log): void {{ {} }};\nconst KNOWN = total();\n"
               "pub const main = fn(): i32 {{ return if (KNOWN != {}) 1 else if (total() != {}) 2 "
               "else 7; }};\n",
               EITHER_WAY,
               body,
               expected,
               expected)) == 7;
}

} // namespace

TEST_CASE("Values are dropped at compile time where they are at run time") {
    CHECK(logs_either_way("let _a = tag(l, 1); let mut _b = tag(l, 2); note(l, 9);", 921));
    CHECK(
        logs_either_way("let a = tag(l, 1); let _b = tag(l, 2); take(move a); note(l, 9);", 5'192));
    CHECK(logs_either_way("let mut a = tag(l, 1); a = tag(l, 2); note(l, 9);", 192));
    CHECK(logs_either_way("let c = kept(l); note(l, c.id + 8);", 291));
    CHECK(logs_either_way("let p = pair(l); take(move p.a); note(l, 9);", 5'192));
    CHECK(logs_either_way("let n = tag(l, 3).peek(); note(l, n + 6);", 39));
    CHECK(logs_either_way("_ = tag(l, 3); let a = tag(l, 1); _ = a; note(l, 9);", 319));
    CHECK(logs_either_way("if (some(l, 1)) |t| { note(l, t.id + 4); } note(l, 9);", 519));
    CHECK(logs_either_way("match (pair(l)) { .{ .a = |x| } => note(l, x.id + 4) } note(l, 9);",
                          5'129));
    CHECK(logs_either_way("for (0..3) |i| { let _a = tag(l, 1 + i); if (i == 1) { break; } }", 12));
    CHECK(logs_either_way("let mut a = tag(l, 1); let _b = builtin.mem_replace(&mut a, tag(l, 2)); "
                          "note(l, 9);",
                          912));
    CHECK(logs_either_way("let .{ .b = |y| } = pair(l); note(l, y.id + 7);", 921));
    CHECK(logs_either_way("let go = fn(log: Log): builtin.Option(Pair) { return .some(.{ .a = "
                          "tag(log, 1), .b = tag(log, fails(true)?) }); }; _ = go(l); note(l, 9);",
                          19));
}

TEST_CASE("What an arm takes is dropped by whoever it was handed to") {
    CHECK(logs_either_way(
        "match (some(l, 1)) { .some(|t|) => take(move t), .none => {} } note(l, 9);", 519));
    CHECK(logs_either_way("match (some(l, 1)) { .some(|mut t|) => { t.id += 1; take(move t); }, "
                          ".none => {} } note(l, 9);",
                          629));
    CHECK(logs_either_way("if (some(l, 1)) |mut t| { t.id += 1; } note(l, 9);", 29));
    CHECK(logs_either_way("let t = match (some(l, 1)) { .some(|t|) => blk: { break :blk t; }, "
                          ".none => tag(l, 2) }; note(l, 9); _ = &t;",
                          91));
}

TEST_CASE("A loop drops each item its iterator gives, however it is captured") {
    CHECK(logs_either_way("for (down(l, 2)) |_| { note(l, 5); } note(l, 9);", 52'519));
    CHECK(logs_either_way("for (down(l, 2)) |_| { break; } note(l, 9);", 29));
    CHECK(logs_either_way("for (down(l, 2)) |t| { note(l, t.id + 4); } note(l, 9);", 62'519));
    CHECK(logs_either_way("for (down(l, 2)) |t| { take(move t); } note(l, 9);", 62'519));
    CHECK(logs_either_way("for (down(l, 2)) |&t| { note(l, t.id + 4); } note(l, 9);", 62'519));
    CHECK(logs_either_way("for (down(l, 2), 0..) |_, i| { if (i == 0) { continue; } note(l, 5); } "
                          "note(l, 9);",
                          2'519));
    // The second ends first, and what the first gave that turn goes too
    CHECK(
        logs_either_way("for (down(l, 2), down(l, 1)) |_, _| { note(l, 5); } note(l, 9);", 52'119));
}

TEST_CASE("An option hands its value on once") {
    CHECK(logs_either_way("let _t = some(l, 1).unwrap(); note(l, 9);", 91));
    CHECK(logs_either_way("let o = some(l, 1); let _t = o.unwrap(); note(l, 9);", 91));
    CHECK(logs_either_way("let _r = some(l, 1).ok_or(4u8); note(l, 9);", 91));
    CHECK(logs_either_way("let mut o = some(l, 1); let _t = o.take(); note(l, 9);", 91));
    CHECK(logs_either_way("let _o = some(l, 1).map(fn(t: Tag): u64 { return t.id; }); note(l, 9);",
                          19));
    CHECK(logs_either_way("let _o = some(l, 1).filter(fn(t: &Tag): bool { return t.id == 2; }); "
                          "note(l, 9);",
                          19));
    CHECK(logs_either_way("let _o = some(l, 1).filter(fn(t: &Tag): bool { return t.id == 1; }); "
                          "note(l, 9);",
                          91));
}

TEST_CASE("A `?` that gives a reference drops nothing behind it") {
    CHECK(logs_either_way("let mut p = pair(l); note(l, through(&mut p).unwrap()); note(l, 9);",
                          2'912));
}

TEST_CASE("Leaving with a part of a temporary drops the rest of it") {
    CHECK(logs_either_way("let _t = first(l); note(l, 9);", 291));
    CHECK(logs_either_way("let _t = second(l); note(l, 9);", 192));
    CHECK(logs_either_way("let h: Held = .{ .t = tag(l, 1), .u = tag(l, 2) }; "
                          "let _o = h.wrapped(); note(l, 9);",
                          291));
}

TEST_CASE("A tuple or an array taken apart drops each element once") {
    CHECK(logs_either_way("let .{ |a|, _ } = two(l); note(l, a.id + 8);", 912));
    CHECK(logs_either_way("let .{ |a|, _ } = two(l); take(move a); note(l, 9);", 5'192));
    CHECK(logs_either_way("let .{ _, |mut b| } = two(l); b.id += 1; note(l, 9);", 931));
    CHECK(logs_either_way("let .{ |a|, _ } = [_]Tag{ tag(l, 1), tag(l, 2) }; take(move a);", 512));
    CHECK(logs_either_way("let .{ _, .{ |a|, _ } } = @as(struct { Tag, Two }, .{ tag(l, 4), "
                          "two(l) }); take(move a); note(l, 9);",
                          51'942));
    CHECK(logs_either_way("let go = fn(log: Log): builtin.Option(Tag) { let o: builtin.Option(Two) "
                          "= .some(two(log)); let .{ |a|, _ } = move o?; return .some(move a); }; "
                          "let _t = go(l); note(l, 9);",
                          291));
}

TEST_CASE("A `for` that takes the items of an array drops each once, at compile time too") {
    constexpr std::string_view three{"let xs = [_]Tag{ tag(l, 1), tag(l, 2), tag(l, 3) }; "};
    const auto                 run{[&](std::string_view loop, u64 expected) {
        CHECK(logs_either_way(fmt::format("{}{} note(l, 9);", three, loop), expected));
    }};
    run("for (move xs) |x| { _ = &x; }", 1'239);
    run("for (move xs) |x| { take(move x); }", 5'162'739);
    run("for (move xs, 0..) |x, i| { _ = &x; if (i == 1) break; }", 1'239);
    run("for (move xs, 0..) |x, i| { _ = &x; if (i == 1) return; }", 123);
    run("for (move xs) |_| {}", 1'239);
}

TEST_CASE("The fields of a type with its own drop go after it, at compile time too") {
    CHECK(logs_either_way("let _o: Own = .{ .log = l, .t = tag(l, 1), .u = tag(l, 2) }; "
                          "note(l, 9);",
                          9'312));
}

TEST_CASE("Each turn of an `unroll` drops by the type it has") {
    CHECK(logs(R"(const Mixed = struct { builtin.Option(Tag), builtin.Option(u64) };
    const pass = fn(from: &mut Mixed, to: &mut Mixed): void {
        unroll for (0..2) |i| {
            match (builtin.mem_replace(&mut from[i], .none)) {
                .some(|v|) => to[i] = .some(move v),
                .none => {},
            }
        }
    };
    const run = fn(): void {
        let mut a: Mixed = .{ .some(tag(1)), .some(2) };
        let mut b: Mixed = .{ .some(tag(3)), .none };
        pass(&mut a, &mut b);
        note(9);
    };)",
               391));
}

TEST_CASE("Each turn of an `unroll` drops the temporaries it makes") {
    const auto body{GENERATE(as<std::string_view>{},
                             "_ = tag(n).peek();",
                             "see(&tag(n));",
                             "if (tag(n).peek() > 0) {}",
                             "while (tag(n).peek() > 0) { break; }")};
    CAPTURE(body);
    CHECK(logs(fmt::format(R"(
        const see = fn(t: &Tag): void {{ _ = t; }};
        const run = fn(): void {{ unroll for ([_]u64{{ 1, 2, 3 }}) |n| {{ {} }} note(9); }};
    )",
                           body),
               1'239));
}

TEST_CASE("The address of a field `unroll` names is of the field, at compile time too") {
    CHECK(helpers::compile_and_run(R"(
        const Counts = struct { a: i32, b: i32 };
        const bump = fn(c: &mut Counts): void {
            unroll for (@typeInfo(Counts).struct.fields) |field| {
                let at = &mut @field(c, field.name);
                at += 3;
            }
        };
        const read = fn(): i32 { let mut c: Counts = .{ .a = 1, .b = 2 }; bump(&mut c); return c.a * c.b; };
        const KNOWN = read();
        pub const main = fn(): i32 { return if (KNOWN == read()) KNOWN else 1; };
    )") == 20);
}

TEST_CASE("A field of an immutable binding with a `mut` field is read at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const Counter = struct { mut n: i32, id: i32 };
        const read = fn(): i32 { let c: Counter = .{ .n = 1, .id = 4 }; return c.id + c.n; };
        const KNOWN = read();
        pub const main = fn(): i32 { return KNOWN; };
    )") == 5);
}

TEST_CASE("A struct whose field was moved out drops only the rest when it is written over") {
    CHECK(logs(R"(
        const run = fn(): void { let mut p = pair(); take(move p.a); p = .{
        .a = tag(3), .n = 0, .b = tag(4) }; note(9); };
    )",
               512'934));
    CHECK(logs(R"(
        const run = fn(): void { let mut p = pair(); take(move p.a); p = undefined; note(9);
        };
    )",
               5'129));
    CHECK(logs(R"(
        const run = fn(): void { let mut t = .{ tag(1), tag(2) }; take(move t.0); t = .{
        tag(3), tag(4) }; note(9); };
    )",
               512'934));
}

TEST_CASE("A field set to `undefined` is dropped once") {
    CHECK(logs(R"(
        const run = fn(): void { let mut p = pair(); p.a = undefined; p.a = tag(7); note(9);
        };
    )",
               1'972));
    CHECK(logs(R"(
        const run = fn(): void { let mut p = pair(); p.a = undefined; note(9); };
    )",
               192));
}

TEST_CASE("`with` drops the fields it replaces") {
    CHECK(logs(R"(
        const run = fn(): void { let p = pair(); let q = move p with .{ .a = tag(3) };
        note(9); _ = &q; };
    )",
               1'932));
}

TEST_CASE("Taking a value apart reads its plain fields in any order") {
    CHECK(logs(R"(
        const run = fn(): void { let .{ .a = |x|, .n = |n| } = pair(); note(n + 9); _ = &x;
        };
    )",
               912));
    CHECK(logs(R"(
        const run = fn(): void { let .{ .a = |x|, .b = |&y| } = pair(); note(y.id + 6);
        _ = &x; };
    )",
               812));
}

TEST_CASE("Each turn of an `unroll` drops what that turn left") {
    CHECK(logs(R"(
        const go = fn(comptime skip: i32): void { unroll for (0..3) |i| {
        let t = tag(@intCast(u64, i) + 1); if comptime (i == skip) { builtin.drop(move t); }
        } };
        const run = fn(): void { go(0); go(2); go(7); };
    )",
               123'123'123));
    CHECK(logs(R"(
        const go = fn(comptime skip: i32): void { let t = tag(1); unroll for (0..3) |i| {
        if comptime (i == skip) { take(move t); } } note(9); };
        const run = fn(): void { go(0); go(7); };
    )",
               51'991));
    CHECK(logs(R"(
        const go = fn(comptime skip: i32): void { unroll for (0..3) |i| {
        let t = tag(@intCast(u64, i) + 1); _ = &t; if comptime (i == skip) { return; } } };
        const run = fn(): void { go(1); };
    )",
               12));
    CHECK(logs(R"(
        const go = fn(comptime skip: i32): void { unroll for (0..3) |i| { let p = pair();
        if comptime (i == skip) { take(move p.a); } } };
        const run = fn(): void { go(1); };
    )",
               1'251'212));
}

TEST_CASE("A pack drops the values it was given, unless it hands them on") {
    CHECK(logs(R"(
        const pk = fn(vs...): void {};
        const run = fn(): void { let t = tag(3); pk(move t); note(9); };
    )",
               39));
    CHECK(logs(R"(
        const g = fn(vs...): void {}; const pk = fn(vs...): void { g(vs...); note(9); };
        const run = fn(): void { let t = tag(3); pk(move t); };
    )",
               39));
    CHECK(logs(R"(
        const pk = fn(vs...): void { unroll for (0..vs.len) |i| { note(vs[i].id + 4); } };
        const run = fn(): void { pk(tag(1), tag(2)); };
    )",
               5'612));
    CHECK(logs(R"(
        const pk = fn(vs...): @TypeOf(vs) { return vs; };
        const run = fn(): void { let t = pk(tag(1), tag(2)); note(9); _ = &t; };
    )",
               912));
    CHECK(logs(R"(
        const D = struct { n: ^mut u64 }; impl Drop for D {
        pub const drop = fn(&mut self): void { *self.n += 5; }; }
        const g = fn(vs...): void {}; const pk = fn(vs...): void { g(vs...); };
        const k = fn(): u64 { let mut n: u64 = 0; let d: D = .{ .n = ^mut n }; pk(move d);
        return n; }; const K = k();
        const run = fn(): void { note(K); note(k()); };
    )",
               55));
}

TEST_CASE("A parameter named `_` is dropped as any other") {
    CHECK(logs(R"(
        const ignore = fn(_: Tag, n: u64): void { note(n); };
        const run = fn(): void { let t = tag(1); ignore(move t, 2); note(9); };
    )",
               219));
}

TEST_CASE("A capture a loop makes again is dropped in the turns that keep it") {
    CHECK(logs(R"(
        const run = fn(): void { for (1..3) |i| { match (some(i)) { .some(|t|) => {
        if (i == 1) { take(move t); } }, .none => {} } } };
    )",
               512));
    CHECK(logs(R"(
        const run = fn(): void { for (1..3) |i| { if (some(i)) |t| { if (i == 1) {
        take(move t); } } } };
    )",
               512));
}

TEST_CASE("A `Result` drops the variant its method leaves behind") {
    CHECK(logs(R"(
        const f = fn(): builtin.Result(u64, Tag) { return .err(tag(1)); };
        const run = fn(): void { note(f().unwrap_or(3)); _ = f().ok_value();
        note(f().map_or(4, fn(n: u64): u64 { return n; })); };
    )",
               13'114));
}

TEST_CASE("A closure that owns something is returned, and drops it at compile time too") {
    CHECK(logs(R"(
        const mk = fn(t: Tag): impl Fn(): u64 { return fn(): u64 |move t| { return t.id; };
        };
        const run = fn(): void { let f = mk(tag(1)); note(f() + 4); };
    )",
               51));
    CHECK(logs(R"(
        const D = struct { n: ^mut u64 }; impl Drop for D {
        pub const drop = fn(&mut self): void { *self.n += 5; }; } const k = fn(): u64 {
        let mut n: u64 = 0; { let d: D = .{ .n = ^mut n }; let _f = fn(): void |move d| {
        _ = &d; }; } return n; }; const K = k();
        const run = fn(): void { note(K); note(k()); };
    )",
               55));
}

TEST_CASE("A generator moved once it has finished is dropped") {
    // The cast hides from the compiler that `g` is what runs, as it refuses the move otherwise
    CHECK(logs(R"(
        const h = gen fn(): u64 { yield 4; }; const st = fn(): auto { let mut g = h();
        let p = @ptrCast(^mut @TypeOf(g), ^mut g);
        while (p.next()) |_| {} return move g; };
        const run = fn(): void { let g = st(); _ = &g; note(1); };
    )",
               1));
}

TEST_CASE("A union with no tag runs its own `drop`") {
    CHECK(logs(R"(
        const U = extern union { a: u32, b: f32 }; impl Drop for U {
        pub const drop = fn(&mut self): void { note(3); }; }
        const run = fn(): void { { let u: U = .{ .a = 1 }; note(@as(u64, u.a)); } note(9); };
    )",
               139));
}

TEST_CASE("An interface of another module may be called `Drop`") {
    CHECK(logs(R"(
        const m = struct { pub const Drop = interface { pub const at = fn(&self): i32; }; };
        const S = struct { n: i32 }; impl m.Drop for S { pub const at = fn(&self): i32 {
        return self.n; }; }
        const run = fn(): void { let a: S = .{ .n = 1 }; let b = a;
        note(@intCast(u64, b.n + a.at())); };
    )",
               2));
}

TEST_CASE("`!std.NeedsDrop` bounds a type with nothing to drop") {
    CHECK(logs(R"(
        const pl = fn(comptime T: type, v: T): void where T: !builtin.NeedsDrop { _ = v;
        note(4); };
        const run = fn(): void { pl(u8, 3); };
    )",
               4));
}

TEST_CASE("Unwrapping a plain value out of a temporary leaves the rest of it to be dropped") {
    CHECK(logs(R"(
        const Held = struct { n: u64, rest: Tag };
        impl builtin.Unwrappable for Held {
            const Output = u64;
            const Residual = void;
            pub const branch = fn(&mut? self): builtin.Flow(&mut? u64, void) {
                return .{ .continue = &mut? self.n };
            };
        }
        const held = fn(): Held { return .{ .n = 4, .rest = tag(1) }; };
        const run = fn(): void { note(held()!); note(9); };
    )",
               419));
}

TEST_CASE("What `if comptime` makes for a statement is dropped once, and what it names isn't") {
    constexpr const char* DECLS{R"(
let mut n: i32 = 0;
const O = struct { x: i32 };
impl builtin.Drop for O { pub const drop = fn(&mut self): void { _ = self; n += 1; }; }
const mk = fn(): O { return .{ .x = 1 }; };
const use = fn(o: &O): i32 { return o.x; };
const eat = fn(o: O): void { _ = &o; };
)"};
    const auto [body, drops]{GENERATE(table<const char*, u32>({
        {"_ = use(if comptime (true) mk() else mk());", 1},
        {"_ = (if comptime (true) mk() else mk()).x;", 1},
        {"_ = use(if comptime (true) (if comptime (false) mk() else mk()) else mk());", 1},
        {"eat(if comptime (true) mk() else mk());", 1},
        {"_ = if comptime (false) mk() else mk();", 1},
        {"let a = mk(); _ = use(if comptime (true) &a else &a);", 1},
        {"let a = mk(); let b = if comptime (true) move a else mk(); _ = &b;", 1},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(fmt::format(
              "{}pub const main = fn(): i32 {{ {{ {} }} return n; }};\n", DECLS, body)) == drops);
}

TEST_CASE("What `if comptime` makes for a statement ends with it") {
    CHECK(logs_either_way("_ = (if comptime (true) tag(l, 1) else tag(l, 2)).peek(); note(l, 9);",
                          19));
    CHECK(logs_either_way("let look = fn(t: &Tag): u64 { return t.id; }; "
                          "_ = look(if comptime (false) tag(l, 1) else tag(l, 2)); note(l, 9);",
                          29));
}

} // namespace ghoti::tests
