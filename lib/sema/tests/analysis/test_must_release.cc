#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(@[must_release] const Task = struct {
    id: i32,
    pub const join = fn(self): i32 { return self.id; };
    pub const detach = fn(self): void {};
    pub const wait = @[releases] fn(&mut self): void { self.id = 0; };
};
const Option = builtin.Option;
const Result = builtin.Result;
const spawn = fn(id: i32): Task { return .{ .id = id }; };
)"};

// Analyzes `body` after `decls`, a `@@` marking where a value let go of is reported, if one is
auto judges(std::string_view body, std::string_view decls = {}) -> void {
    auto source{fmt::format(
        "{}{}\npub const run = fn(b: bool): void {{\n    {}\n}};\n", PRELUDE, decls, body)};
    CAPTURE(body, decls);
    const auto at{source.find("@@")};
    if (at == std::string::npos) { return helpers::expect_accepted(source); }
    source.erase(at, 2);
    const auto before{std::string_view{source}.substr(0, at)};
    const auto line{static_cast<usize>(std::ranges::count(before, '\n'))};
    const auto column{at - (before.rfind('\n') + 1)};
    helpers::expect_diagnostics(source,
                                sema::diagnostic{error::UNRELEASED_VALUE, std::pair{line, column}});
}

// The one error analysis reports for `source` after the prelude
[[nodiscard]] auto error_of(std::string_view source) -> sema::diagnostic {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}", PRELUDE, source));
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    return *found.errors.begin();
}

} // namespace

TEST_CASE("Every path out of a scope releases what it holds") {
    judges("let t = spawn(1); if (b) { t.detach(); } else { _ = t.join(); }");
    judges("@@let t = spawn(1); if (b) return; t.detach();");
    judges("let t = spawn(1); if (b) { t.detach(); return; } t.detach();");
    judges("let t = spawn(1); @panic(\"no\");");
    judges("let mut t = spawn(1); for (0..3) |_| { _ = t.id; } t.detach();");
    judges("for (0..3) |i| { @@let t = spawn(1); if (i == 1) continue; t.detach(); }");
    judges("for (0..3) |i| { @@let t = spawn(1); if (i == 1) break; t.detach(); }");
    judges("let mut o: Option(Task) = .none;");
}

TEST_CASE("An option or a result owes what it holds") {
    judges("@@let mut o: Option(Task) = .none; o = .some(spawn(1));");
    judges("let mut o: Option(Task) = .none; o = .some(spawn(1)); if (move o) |t| { "
           "t.detach(); }");
    judges("let mut o: Option(Task) = .some(spawn(1)); let was = builtin.mem_replace(&mut o, "
           ".none); if (move was) |t| t.detach(); if (move o) |t| t.detach();");
    judges("let o: Option(Task) = .some(spawn(1)); @@if (move o) |_| {}");
    judges("let o: Option(Task) = .some(spawn(1)); @@if (move o) |&t| { _ = t.id; }");
    judges("let o: Option(Task) = .some(spawn(1)); match (move o) { .some(|t|) => t.detach(), "
           ".none => {} }");
    judges("let o: Option(Task) = .some(spawn(1)); match (move o) { .some(|t|) => t.detach(), "
           "_ => {} }");
    judges("let o: Option(Task) = .some(spawn(1)); @@match (move o) { .none => {}, _ => {} }");
    judges("let o: Option(Task) = .some(spawn(1)); @@match (move o) { .some => {}, .none => {} "
           "}");
    judges("let r = f(1); if (move r) |t| { t.detach(); } else |e| { _ = e; }",
           "const f = fn(i: i32): Result(Task, i32) { if (i > 3) return .err(1); return "
           ".ok(spawn(i)); };");
    judges("_ = g();",
           "const f = fn(i: i32): Result(Task, i32) { if (i > 3) return .err(1); return "
           ".ok(spawn(i)); }; const g = fn(): Result(i32, i32) { let t = f(1)?; return "
           ".ok(t.join()); };");
    judges("_ = g();",
           "const f = fn(i: i32): Result(Task, i32) { if (i > 3) return .err(1); return "
           ".ok(spawn(i)); }; const g = fn(): Result(i32, i32) { @@let t = f(1)?; let u = "
           "f(2)?; return .ok(t.join() + u.join()); };");
    judges("_ = g();",
           "const f = fn(i: i32): Result(Task, i32) { if (i > 3) return .err(1); return "
           ".ok(spawn(i)); }; const g = fn(): Result(i32, i32) { let t = f(1)?; errdefer "
           "t.detach(); let u = f(2)?; return .ok(t.join() + u.join()); };");
    judges("_ = g();",
           "const f = fn(i: i32): Result(Task, i32) { if (i > 3) return .err(1); return "
           ".ok(spawn(i)); }; const g = fn(): Result(i32, i32) { @@let t = f(1)?; errdefer "
           "t.detach(); let u = f(2)?; return .ok(u.join()); };");
}

TEST_CASE("The parts of a value are released on their own") {
    judges("let p = Pair{ .a = spawn(1), .n = 3 }; p.a.detach();",
           "const Pair = struct { a: Task, n: i32 };");
    judges("@@let p = Pair{ .a = spawn(1), .n = 3 }; _ = p.n;",
           "const Pair = struct { a: Task, n: i32 };");
    judges("@@let p = Pair{ .a = spawn(1), .n = spawn(2) }; p.a.detach();",
           "const Pair = struct { a: Task, n: Task };");
    judges("let mut p = Pair{ .a = spawn(1), .n = spawn(2) }; p.a.wait(); p.n.detach();",
           "const Pair = struct { a: Task, n: Task };");
    judges("@@let mut p = Pair{ .a = spawn(1), .n = spawn(2) }; p.a.wait();",
           "const Pair = struct { a: Task, n: Task };");
    judges("let .{ |x|, |y| } = pair(); x.detach(); y.detach();",
           "const pair = fn(): struct { Task, Task } { return .{ spawn(1), spawn(2) }; };");
    judges("let .{ |x|, |@@y| } = pair(); x.detach(); _ = y.id;",
           "const pair = fn(): struct { Task, Task } { return .{ spawn(1), spawn(2) }; };");
    judges("@@let .{ |x|, _ } = pair(); x.detach();",
           "const pair = fn(): struct { Task, Task } { return .{ spawn(1), spawn(2) }; };");
}

TEST_CASE("A value handed to a function is released there") {
    judges("take(spawn(1));", "const take = fn(t: Task): void { t.detach(); };");
    judges("take(spawn(1));", "const take = fn(@@t: Task): void { _ = t.id; };");
    judges("builtin.drop@@(spawn(1));");
    judges("builtin.mem_forget(spawn(1));");
    judges("let mut t = spawn(1); rel(&mut t);",
           "const rel = fn(@[releases] t: &mut Task): void { t.wait(); };");
    judges("@@let mut t = spawn(1); rel(&mut t);",
           "const rel = fn(t: &mut Task): void { t.wait(); };");
    judges("let mut t = spawn(1); rel(&mut t);",
           "const rel = fn(@[releases] t: &mut auto): void { t.wait(); };");
}

TEST_CASE("A value is owed again once it is written") {
    judges("@@let mut t = spawn(1); t.wait(); t = spawn(2);");
    judges("let mut t = spawn(1); t.wait(); t = spawn(2); t.wait();");
    judges("_ = mk();",
           "const mk = fn(): i32 { let t = spawn(1); let u = give(move t); return u.join(); }; "
           "const give = fn(t: Task): Task { return t; };");
    judges("_ = h(false);",
           "const h = fn(b: bool): Option(i32) { let t = if (b) spawn(1) else return .none; "
           "return .some(t.join()); };");
    judges("let mut t: Task = undefined; t = spawn(1); t.detach();");
    judges("@@let mut t: Task = undefined; if (b) { t = spawn(1); }");
    judges("let mut t: Task = undefined;");
}

TEST_CASE("A closure can not take a value that must be released") {
    judges("let t = spawn(1); let f = @@fn(): i32 |move t| { return t.id; }; _ = f();");
    judges("let t = spawn(1); let f = fn(): i32 |&t| { return t.id; }; _ = f(); t.detach();");
}

TEST_CASE("An array gives its items to the loop that takes them") {
    judges("let a = [_]Task{ spawn(1), spawn(2) }; for (move a) |t| { t.detach(); }");
    judges("@@let a = [_]Task{ spawn(1), spawn(2) }; for (a) |&t| { _ = t.id; }");
}

TEST_CASE("What a branch or a function gives is released where it goes") {
    judges("let t = spawn(1); let u = if (b) move t else blk: { t.detach(); break :blk "
           "spawn(3); }; u.detach();");
    judges("let t = spawn(1); let u = move t; u.detach();");
}

TEST_CASE("A future or a generator releases what it holds however it stops") {
    judges("builtin.mem_forget(work());",
           "const work = async fn(): i32 { @@let t = spawn(1); other().await; return t.join(); "
           "}; const other = async fn(): void {};");
    judges("builtin.mem_forget(work());",
           "const work = async fn(): i32 { let t = spawn(1); defer t.detach(); other().await; "
           "return 1; }; const other = async fn(): void {};");
    judges("builtin.mem_forget(work());",
           "const work = async fn(): i32 { let t = spawn(1); return t.join(); };");
    judges("_ = work();", "const work = async fn(): i32 { let t = spawn(1); return t.join(); };");
    judges("_ = work@@();",
           "const work = async fn(): i32 { let t = spawn(1); defer t.detach(); other().await; "
           "return 1; }; const other = async fn(): void {};");
    judges("_ = outer();",
           "const work = async fn(): i32 { return 1; }; const outer = async fn(): i32 { return "
           "work().await; };");
    judges("_ = outer@@();",
           "const work = async fn(): i32 { let t = spawn(1); defer t.detach(); other().await; "
           "return 1; }; const other = async fn(): void {}; const outer = async fn(): i32 { "
           "return work().await; };");
    judges("_ = work@@(spawn(2));", "const work = async fn(t: Task): i32 { return t.join(); };");
    judges("_ = work@@();",
           "const work = async fn(): i32 { defer other().await; other().await; return 1; }; "
           "const other = async fn(): void {};");
    judges("_ = work();",
           "const work = async fn(): i32 { defer done(); other().await; return 1; }; const "
           "other = async fn(): void {}; const done = fn(): void {};");
    judges("builtin.mem_forget(make());",
           "const make = gen fn(): i32 { @@let t = spawn(1); yield 1; t.detach(); };");
    judges("@@let mut g = make(); _ = g.next();",
           "const make = gen fn(): i32 { let t = spawn(1); defer t.detach(); yield 1; };");
    judges("let mut g = make(); _ = g.next();",
           "const make = gen fn(): i32 { let t = spawn(1); t.detach(); yield 1; };");
}

TEST_CASE("Generics are checked by what they are given") {
    judges("idd(spawn(1));", "const idd = fn(@@x: auto): void { _ = &x; };");
    judges("idd(spawn(1));", "const idd = fn(x: auto): void { x.detach(); };");
    judges("idd(Task, spawn(1));", "const idd = fn(comptime T: type, @@x: T): void {};");
    judges("idd(Task, spawn(1));", "const idd = fn(comptime T: type, @@x: T): void {};");
    judges("idd(i32, 1);", "const idd = fn(comptime T: type, x: T): void {};");
}

TEST_CASE("Compile time follows the same rules") {
    judges("_ = KNOWN;",
           "const KNOWN = calc(); const calc = fn(): i32 { let t = spawn(3); return t.join(); "
           "};");
    judges("_ = KNOWN;",
           "const KNOWN = calc(); const calc = fn(): i32 { @@let t = spawn(3); return t.id; "
           "};");
    judges("_ = KNOWN;",
           "const KNOWN = calc(); const calc = fn(): i32 { let mut t = spawn(3); t.wait(); "
           "return t.id; };");
    judges("_ = KNOWN;",
           "const KNOWN = calc(); const calc = fn(): i32 { @@let mut t = spawn(3); t.wait(); "
           "t = spawn(4); return t.id; };");
}

TEST_CASE("A condition marks only the instances it holds for") {
    judges("let bx: Box2(i32) = .{ .v = 1 }; _ = bx.v;",
           "@[must_release(@implements(T, builtin.MustRelease))] const Box2 = fn(comptime T: "
           "type): type { return struct { v: T, pub const take = fn(self): T { return "
           "builtin.mem_replace(&mut self.v, undefined); }; }; };");
    judges("@@let bx: Box2(i32) = .{ .v = 1 }; _ = bx.v;",
           "@[must_release(@sizeOf(T) == 4)] const Box2 = fn(comptime T: type): type { return "
           "struct { v: T }; };");
    judges("let bx: Box2(u8) = .{ .v = 1 }; _ = bx.v;",
           "@[must_release(@sizeOf(T) == 4)] const Box2 = fn(comptime T: type): type { return "
           "struct { v: T }; };");
}

TEST_CASE("`MustRelease` is answered from what a type holds") {
    judges("comptime { @assert(@implements(Task, builtin.MustRelease)); "
           "@assert(@implements([2]Task, builtin.MustRelease)); "
           "@assert(@implements(Option(Task), builtin.MustRelease)); "
           "@assert(!@implements(&Task, builtin.MustRelease)); @assert(!@implements(i32, "
           "builtin.MustRelease)); @assert(!@implements(Task, builtin.Copy)); "
           "@assert(@implements(Task, builtin.NeedsDrop)); }");
}

TEST_CASE("An interface says that its impls release") {
    judges("let mut g: G = .{ .n = 1 }; g.finish();",
           "const Fin = interface { @[releases] pub const finish = fn(&mut self): void; }; "
           "@[must_release] const G = struct { n: i32 }; impl Fin for G { pub const finish = "
           "fn(&mut self): void { self.n = 0; }; }");
    judges("@@let mut g: G = .{ .n = 1 }; g.finish();",
           "const Fin = interface { pub const finish = fn(&mut self): void; }; @[must_release] "
           "const G = struct { n: i32 }; impl Fin for G { pub const finish = fn(&mut self): "
           "void { self.n = 0; }; }");
    judges("let mut t = spawn(1); let d: &mut dyn Fin = &mut t; d.finish(); t.detach();",
           "const Fin = interface { @[releases] pub const finish = fn(&mut self): void; }; "
           "impl Fin for Task { pub const finish = fn(&mut self): void { self.id = 0; }; }");
}

TEST_CASE("An arm releases what it matches") {
    judges("let u: U = .{ .a = spawn(1) }; match (move u) { .a(|t|) => t.detach(), .b(|@@t|) "
           "=> { _ = t.id; }, .c => {} }",
           "const U = union(enum) { a: Task, b: Task, c: i32 };");
    judges("let u: U = .{ .a = spawn(1) }; @@match (move u) { .a(|t|) => t.detach(), _ => {} }",
           "const U = union(enum) { a: Task, b: Task, c: i32 };");
    judges("let u: U = .{ .c = 1 }; _ = &u;",
           "const U = union(enum) { a: Task, b: Task, c: i32 };");
    judges("let .some(|t|) = opt() else return; t.detach();",
           "const opt = fn(): Option(Task) { return .none; };");
    judges("let .some(|@@t|) = opt() else return; _ = t.id;",
           "const opt = fn(): Option(Task) { return .none; };");
    judges("@@let .ok(|t|) = res() else return; t.detach();",
           "const res = fn(): Result(Task, Task) { return .ok(spawn(1)); };");
    judges("let t = opt().unwrap(); t.detach();",
           "const opt = fn(): Option(Task) { return .some(spawn(1)); };");
    judges("while (opt()) |t| { t.detach(); break; }",
           "const opt = fn(): Option(Task) { return .some(spawn(1)); };");
    judges("while (opt()) |@@t| { if (t.id == 1) break; t.detach(); }",
           "const opt = fn(): Option(Task) { return .some(spawn(1)); };");
}

TEST_CASE("A field is owed once something is written to it") {
    judges("let mut h: H = .{}; h.set(); if (move h.t) |t| { t.detach(); }",
           "const H = struct { t: Option(Task) = .none, const set = fn(&mut self): void { "
           "self@@.t = .some(spawn(1)); }; };");
    judges("let mut h: H = .{}; h.t = .none;", "const H = struct { t: Option(Task) = .none };");
    judges("let h = fresh(); if (move h.t) |t| { t.detach(); }",
           "const H = struct { t: Option(Task) = .none, n: i32 = 0 }; const fresh = fn(): H { "
           "return .{}; };");
}

TEST_CASE("A `defer` counts where it always releases") {
    judges("let a = spawn(1); let b2 = spawn(2); defer { a.detach(); b2.detach(); }");
    judges("let t = spawn(1); defer { if (b) { t.detach(); } else { _ = t.join(); } }");
    judges("@@let t = spawn(1); defer { if (b) { t.detach(); } }");
}

TEST_CASE("Taking a parameter apart releases its parts") {
    judges("p(.{ .a = spawn(1), .n = 1 });",
           "const Pair = struct { a: Task, n: i32 }; const p = fn(x: Pair): void { let .{ .a = "
           "|a|, .n = |_| } = move x; a.detach(); };");
}
TEST_CASE("The error says how a value is released, where it goes, and offers a `defer`") {
    constexpr std::string_view source{"pub const run = fn(b: bool): void {\n"
                                      "    let t = spawn(1);\n"
                                      "    if (b) return;\n"
                                      "};\n"};
    const auto                 found{error_of(source)};
    CHECK(found.get_error() == error::UNRELEASED_VALUE);
    CHECK(found.get_message()->contains("`join`, `detach` or `wait`"));
    REQUIRE(found.get_fixes().size() == 1);
    CHECK(helpers::edited(fmt::format("{}{}", PRELUDE, source), found.get_fixes()[0].edits)
              .contains("    let t = spawn(1);\n    defer t.detach();\n    if (b) return;\n"));

    // One that something releases already would be released twice
    CHECK(error_of("pub const run = fn(b: bool): void {\n    let t = spawn(1);\n"
                   "    if (b) return;\n    t.detach();\n};\n")
              .get_fixes()
              .empty());
}

TEST_CASE("A value a generic lets go of is reported where the generic is used") {
    const auto found{error_of("const lose = fn(x: auto): void { _ = &x; };\n"
                              "pub const run = fn(): void { lose(spawn(1)); };\n")};
    CHECK(found.get_error() == error::UNRELEASED_VALUE);
}

TEST_CASE("A type is `@[must_release]` or drops itself, unless a condition chooses") {
    helpers::expect_diagnostics(
        "@[must_release] const T = struct { n: i32 };\n"
        "impl builtin.Drop for T { pub const drop = fn(&mut self): void { self.n = 0; }; }\n"
        "pub const run = fn(t: &T): i32 { return t.n; };\n",
        sema::diagnostic{error::ILLEGAL_DROP_IMPL, std::pair{1UZ, 0UZ}});
    helpers::expect_accepted(
        "@[must_release(@implements(T, builtin.MustRelease))]\n"
        "const Held = fn(comptime T: type): type { return struct { at: ^mut T }; };\n"
        "impl(T: type) builtin.Drop for Held(T) { pub const drop = fn(&mut self): void { _ = "
        "self; }; }\n"
        "pub const run = fn(p: ^mut i32): void { let h: Held(i32) = .{ .at = p }; _ = &h; };\n");
}

TEST_CASE("The attributes are refused where they say nothing") {
    const auto misplaced{[](std::string_view source, usize line, usize column) {
        helpers::expect_diagnostics(
            source, sema::diagnostic{error::ILLEGAL_ATTRIBUTE, std::pair{line, column}});
    }};
    misplaced("@[must_release] pub const N: i32 = 1;\n", 0, 2);
    misplaced(
        "pub const S = struct { n: i32, pub const f = @[releases] fn(&self): void {}; };\n", 0, 47);
    misplaced("pub const f = @[releases] fn(n: i32): void { _ = n; };\n", 0, 16);
    misplaced("pub const f = fn(@[releases] n: &i32): void { _ = n; };\n", 0, 19);
    misplaced("pub const I = interface { @[releases] pub const f = fn(&self): void; };\n", 0, 28);
    misplaced("@[must_release(3)] const S = struct { n: i32 };\n"
              "pub const f = fn(s: S): i32 { return s.n; };\n",
              0,
              15);
}

TEST_CASE("A method that takes `self` apart releases each part itself") {
    judges("let u: U = .{ .a = spawn(1) }; u.done();",
           "@[must_release] const U = struct { a: Task, pub const done = fn(self): void { let a = "
           "move self.a; a.detach(); }; };\n");
    judges("let u: U = .{ .a = spawn(1) }; u.done();",
           "@[must_release] const U = union(enum) { a: Task, b: i32, pub const done = fn(self): "
           "void { match (move self) { .a(|t|) => t.detach(), .b => {} } }; };\n");
    CHECK(error_of("@[must_release] const U = union(enum) { a: Task, b: i32, pub const done = "
                   "fn(self): void {}; };\npub const run = fn(): void { let u: U = .{ .a = "
                   "spawn(1) }; u.done(); };\n")
              .get_error() == error::UNRELEASED_VALUE);
}

TEST_CASE("Only a type's own method releases it by taking `self`") {
    CHECK(error_of("const Eat = interface { pub const eat = fn(self): void; };\n"
                   "impl(T: type) Eat for T { pub const eat = fn(self): void {}; }\n"
                   "pub const run = fn(): void { let t = spawn(1); t.eat(); };\n")
              .get_error() == error::UNRELEASED_VALUE);
}

TEST_CASE("A `@[releases]` parameter counts however the function is called") {
    constexpr std::string_view decls{
        "const Rel = interface { pub const rel = fn(&self, @[releases] t: &mut Task): void; };\n"
        "const R = struct { n: i32, pub const own = fn(&self, @[releases] t: &mut Task): void { "
        "t.wait(); }; };\n"
        "impl Rel for R { pub const rel = fn(&self, t: &mut Task): void { t.wait(); }; }\n"};
    judges("let r: R = .{ .n = 1 }; let mut t = spawn(1); r.own(&mut t);", decls);
    judges("let r: R = .{ .n = 1 }; let mut t = spawn(1); r.rel(&mut t);", decls);
    judges("let r: R = .{ .n = 1 }; let d: &dyn Rel = &r; let mut t = spawn(1); d.rel(&mut t);",
           decls);
}

TEST_CASE("Writing a plain field of a released value owes nothing") {
    judges("let mut t = spawn(1); t.wait(); t.id = 0;");
    judges("let mut t = spawn(1); t.wait(); let id = &mut t.id; id = 4;");
}

TEST_CASE("A field released at compile time is seen to be") {
    helpers::expect_accepted(fmt::format(
        "{}const P = struct {{ a: Task, b: i32 }};\nconst calc = fn(): i32 {{ let mut p: P = .{{ "
        ".a = spawn(1), .b = 2 }}; p.a.wait(); return p.b; }};\npub const K = calc();\n",
        PRELUDE));
}

TEST_CASE("`Option` and `Result` let go of nothing that must be released") {
    const auto found{error_of("const some = fn(): Option(Task) { return .some(spawn(1)); };\n"
                              "pub const run = fn(): void { let t = some().unwrap_or(spawn(2)); "
                              "t.detach(); };\n")};
    CHECK(found.get_error() == error::UNRELEASED_VALUE);
    // It is for the caller to fix, on the line after the 9 of the prelude and the declaration
    REQUIRE(found.get_span());
    CHECK(found.get_span()->start.line == 10);
}

TEST_CASE("A generator that hands on what must be released holds none of it") {
    judges("for (made()) |t| { t.detach(); }",
           "const made = gen fn(): Task { yield spawn(1); yield spawn(2); };\n");
}

TEST_CASE("A future holds what must be released though something larger shares its memory") {
    helpers::expect_accepted(
        "@[must_release] const W = struct { done: bool = false };\n"
        "const Poll = builtin.Poll;\nconst Option = builtin.Option;\n"
        "impl builtin.Future for W {\n    const Output = void;\n"
        "    pub const poll = fn(&mut self, _: &mut builtin.Context): Poll(void) { return .ready; "
        "};\n"
        "    pub const poll_cancel = fn(&mut self, _: &mut builtin.Context): Poll(Option(void)) { "
        "return .ready(.none); };\n}\n"
        "const V = struct { words: [8]u64 };\n"
        "impl builtin.Future for V {\n    const Output = void;\n"
        "    pub const poll = fn(&mut self, _: &mut builtin.Context): Poll(void) { return .ready; "
        "};\n"
        "    pub const poll_cancel = fn(&mut self, _: &mut builtin.Context): Poll(Option(void)) { "
        "return .ready(.none); };\n}\n"
        "const both = async fn(): void { { let w: W = .{}; w.await; } { let v: V = .{ .words = "
        "@splat(1) }; v.await; } };\n"
        "comptime { @assert(@implements(@TypeOf(both()), builtin.MustRelease)); }\n");
}

TEST_CASE("`with` over a field that holds nothing to release is fine") {
    constexpr std::string_view decls{
        "const H = struct { task: Option(Task), n: i32 };\n"
        "const end = fn(h: H): void { match (move h) { .{ .task = |t| } => { if (move t) |x| { "
        "x.detach(); } } } };\n"};
    judges("let h: H = .{ .task = .none, .n = 3 }; end(move h with .{ .task = .none });", decls);
    judges(
        "let h: H = .{ .task = .some(spawn(1)), .n = 3 }; end(@@move h with .{ .task = .none });",
        decls);
}

TEST_CASE("The items of an array are released one by one") {
    constexpr std::string_view decls{
        "const rel = fn(@[releases] t: &mut Task): void { t.wait(); };\n"};
    judges("let mut a = [_]Task{ spawn(1), spawn(2) }; a[0].wait(); rel(&mut a[1]);", decls);
    judges("@@let mut a = [_]Task{ spawn(1), spawn(2) }; a[0].wait();", decls);
    helpers::expect_accepted(fmt::format("{}{}const calc = fn(): i32 {{ let mut a = [_]Task{{ "
                                         "spawn(1), spawn(2) }}; rel(&mut a[0]); "
                                         "a[1].wait(); return 5; }};\npub const K = calc();\n",
                                         PRELUDE,
                                         decls));
}

TEST_CASE("One let go of in a type made for it is reported where the program calls it") {
    constexpr std::string_view SLOT{R"(const Slot = fn(comptime T: type): type {
    return struct {
        n: i32 = 0,
        pub const put = fn(&mut self, item: T): void { self.n += 1; };
        pub const twice = fn(&mut self, item: T): void { self.put(move item); };
    };
};
)"};
    const auto                 direct{
        error_of(fmt::format("{}pub const run = fn(): void {{\n    let mut s: Slot(Task) = .{{}};\n"
                             "    s.put(spawn(1));\n}};\n",
                             SLOT))};
    CHECK(direct.get_error() == error::UNRELEASED_VALUE);
    REQUIRE(direct.get_span());
    const auto made{
        static_cast<usize>(std::ranges::count(PRELUDE, '\n') + std::ranges::count(SLOT, '\n'))};
    // In one file the error stays at the value, and a note leads to the call
    REQUIRE(direct.get_notes().size() == 1);
    CHECK(direct.get_notes()[0].text == "in the instance of 'test.Slot(Task).put' called here");
    REQUIRE(direct.get_notes()[0].at);
    CHECK(direct.get_notes()[0].at->span.start.line == made + 2);

    const auto through{
        error_of(fmt::format("{}pub const run = fn(): void {{\n    let mut s: Slot(Task) = .{{}};\n"
                             "    s.twice(spawn(1));\n}};\n",
                             SLOT))};
    REQUIRE(through.get_notes().size() == 2);
    CHECK(through.get_notes()[1].text == "in the instance of 'test.Slot(Task).twice' called here");
}

TEST_CASE("One let go of by another module's type is reported at the call that gave it") {
    mod::memory_loader loader;
    loader.add("slot.gh",
               "pub const Slot = fn(comptime T: type): type {\n"
               "    return struct {\n"
               "        n: i32 = 0,\n"
               "        pub const put = fn(&mut self, item: T): void { self.n += 1; };\n"
               "    };\n"
               "};\n");
    loader.add(helpers::TEST_FILENAME,
               fmt::format("import \"slot.gh\" as slot;\n{}pub const run = fn(): void {{\n"
                           "    let mut s: slot.Slot(Task) = .{{}};\n    s.put(spawn(1));\n}};\n",
                           PRELUDE));
    const auto found{
        helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {})};
    REQUIRE(found.errors.size() == 1);
    const auto& reported{*found.errors.begin()};
    CHECK(reported.get_error() == error::UNRELEASED_VALUE);
    REQUIRE(reported.get_span());
    CHECK(reported.get_span()->start.line ==
          static_cast<usize>(std::ranges::count(PRELUDE, '\n')) + 3);
    REQUIRE(!reported.get_notes().empty());
    const auto& note{reported.get_notes().front()};
    CHECK(note.text == "the value is let go of by this");
    REQUIRE(note.at);
    CHECK(note.at->span.start.line == 3);
}

} // namespace ghoti::tests
