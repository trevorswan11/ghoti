#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// An allocator, one that is reset all at once, and a list that keeps the one it was given
constexpr std::string_view PRELUDE{R"(
const Error = enum { out_of_memory };
const Result = fn(comptime T: type): type { return builtin.Result(T, Error); };
@[allocator] const Alloc = struct<'r> {
    at: ^mut opaque,
    pub const alloc = fn(self, n: usize): Result([]mut u8) { _ = self; _ = n; return .err(.out_of_memory); };
    pub const free = fn(self, @[releases] mem: []mut u8): void { _ = self; _ = mem; };
};
const HEAP: Alloc = .{ .at = nullptr };
const Arena = struct {
    backing: Alloc<'self>,
    pub const new = fn(backing: Alloc): Arena { return .{ .backing = backing }; };
    pub const allocator = fn(&mut self): Alloc { _ = self; return .{ .at = nullptr }; };
    @[invalidates] pub const reset = fn(&mut self): void { _ = self; };
};
impl builtin.Drop for Arena { pub const drop = fn(&mut self): void { _ = self; }; }
const List = struct {
    items: []'self mut u8,
    allocator: Alloc<'self>,
    pub const new = fn(allocator: Alloc): List { return .{ .items = &.{}, .allocator = allocator }; };
    pub const from = fn(allocator: Alloc, items: []mut u8): List {
        return .{ .items = items, .allocator = allocator };
    };
    @[invalidates] pub const push = fn(&mut self, x: u8): Result(void) {
        let more = self.allocator.alloc(self.items.len + 1)?;
        more[0] = x;
        self.allocator.free(self.items);
        self.items = more;
        return .ok;
    };
};
impl builtin.Drop for List { pub const drop = fn(&mut self): void { self.allocator.free(self.items); }; }
const see = fn(x: []u8): void { _ = x; };
)"};

[[nodiscard]] auto raised(std::string_view source) -> std::vector<error> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    const auto         found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
    std::vector<error> codes;
    for (const auto& reported : found.errors) { codes.emplace_back(reported.get_error()); }
    return codes;
}

[[nodiscard]] auto in_body(std::string_view body) -> std::vector<error> {
    return raised(fmt::format(
        "pub const run = fn(a: Alloc): Result(void) {{ _ = &a; {} return .ok; }};", body));
}

auto outlived(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(in_body(body) == std::vector{error::BORROW_OUTLIVED});
}

auto accepted(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(in_body(body).empty());
}

} // namespace

TEST_CASE("Memory doesn't outlive the allocator it came from") {
    outlived("let mut arena: Arena = .new(a); let s = arena.allocator().alloc(4)?; "
             "builtin.drop(move arena); see(s);");
    outlived("let mut kept: []u8 = \"\"; { let mut arena: Arena = .new(a); "
             "kept = arena.allocator().alloc(4)?; } see(kept);");
    outlived("let mut arena: Arena = .new(a); let s = arena.allocator().alloc(4)?; "
             "arena.reset(); see(s);");
    // The handle borrows the arena, which is still there
    accepted("let mut arena: Arena = .new(a); let handle = arena.allocator(); "
             "see(handle.alloc(4)?); arena.reset(); see(handle.alloc(4)?);");
    accepted("let mut one: Arena = .new(a); let mut two: Arena = .new(a); "
             "let s = one.allocator().alloc(4)?; two.reset(); see(s);");
    // An arena on an arena lives by it
    outlived("let mut outer: Arena = .new(a); let mut inner: Arena = .new(outer.allocator()); "
             "let s = inner.allocator().alloc(4)?; outer.reset(); see(s);");
}

TEST_CASE("Freed memory isn't used again") {
    outlived("let s = a.alloc(4)?; a.free(s); see(s);");
    outlived("let s = a.alloc(4)?; a.free(s); a.free(s);");
    outlived("let s = a.alloc(4)?; let part = s[1..]; a.free(s); see(part);");
    outlived("let s = HEAP.alloc(4)?; HEAP.free(s); see(s);");
    CHECK(raised("pub const f = fn(a: Alloc, @[releases] m: []mut u8): u8 { a.free(m); return "
                 "m[0]; };") == std::vector{error::BORROW_OUTLIVED});
    accepted("let s = a.alloc(4)?; let t = a.alloc(4)?; a.free(s); see(t);");
    accepted("for (0..3) |_| { let s = a.alloc(4)?; defer a.free(s); see(s); }");
    // Each turn frees the one before it
    accepted("let mut s = a.alloc(1)?; for (0..3) |_| { let next = a.alloc(2)?; a.free(s); "
             "s = next; } see(s); a.free(s);");
    // Which of several items this is isn't known
    accepted("let all: [2][]mut u8 = .{ a.alloc(1)?, a.alloc(1)? }; for (all) |m| { a.free(m); }");
    // Only a failure runs an `errdefer`
    CHECK(raised("pub const f = fn(a: Alloc): Result([]mut u8) { let s = a.alloc(4)?; "
                 "errdefer a.free(s); see(a.alloc(1)?); return .ok(s); };")
              .empty());
    accepted("let s = a.alloc(4)?; errdefer a.free(s); see(a.alloc(1)?); a.free(s);");
}

TEST_CASE("What a value owns lives by the allocator it was made with") {
    outlived("let mut arena: Arena = .new(a); let mut list: List = .new(arena.allocator()); "
             "arena.reset(); list.push(1)?;");
    outlived("let mut list: List = .new(a); { let mut arena: Arena = .new(a); "
             "list = .new(arena.allocator()); } list.push(1)?;");
    CHECK(raised("pub const f = fn(a: Alloc): List { let mut arena: Arena = .new(a); "
                 "return .new(arena.allocator()); };") == std::vector{error::BORROW_OUTLIVED});
    // Which a type that holds one needs no region for
    outlived("const Names = struct { list: List }; let mut arena: Arena = .new(a); "
             "let names: Names = .{ .list = .new(arena.allocator()) }; arena.reset(); "
             "see(names.list.items);");
    accepted("let mut arena: Arena = .new(a); { let mut list: List = .new(arena.allocator()); "
             "list.push(1)?; } arena.reset();");
    CHECK(raised("pub const f = fn(a: Alloc): List { return .new(a); }; "
                 "pub const g = fn(l: &List): List { return .new(l.allocator); }; "
                 "pub const h = fn(a: Alloc, m: []mut u8): List { return .from(a, m); };")
              .empty());
}

TEST_CASE("A method keeps memory from an allocator only when its signature says so") {
    const auto sets{[](std::string_view signature, std::string_view main = "") {
        return raised(fmt::format("const Holder = struct {{ list: List, @[invalidates] "
                                  "pub const set = fn{}: void {{ self.list = .new(a); }}; }}; "
                                  "pub const run = fn(h: Alloc): Result(void) {{ "
                                  "let mut holder: Holder = .{{ .list = .new(h) }}; {} "
                                  "holder.set(h); return .ok; }};",
                                  signature,
                                  main));
    }};
    CHECK(sets("(&mut self, a: Alloc)") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(sets("<'r: 'self>(&mut self, a: Alloc<'r>)").empty());
    // Which the caller is then held to
    CHECK(sets("<'r: 'self>(&mut self, a: Alloc<'r>)",
               "{ let mut arena: Arena = .new(h); holder.set(arena.allocator()); }") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(
        raised("pub const f = fn(arena: &mut Arena): List { return .new(arena.allocator()); };") ==
        std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("A handle that keeps no allocator still lives by the one it was made with") {
    constexpr std::string_view SHARED{
        "@[allocator] const Origin = struct<'r> {}; "
        "@[move_only] const Shared = struct { at: ^mut opaque, mem: Origin<'self> = .{}, "
        "pub const new = fn(a: Alloc): Shared { _ = a; return .{ .at = nullptr }; }; "
        "pub const another = fn(&self): Shared { return .{ .at = self.at }; }; "
        "pub const read = fn(&self): bool { return self.at == nullptr; }; "
        "pub const detach = fn(self): void where 'self: 'static { _ = self; }; }; "};
    const auto        body{[&](std::string_view source) {
        return raised(fmt::format("{}pub const run = fn(a: Alloc): void {{ _ = &a; "
                                  "let mut arena: Arena = .new(a); {} }};",
                                  SHARED,
                                  source));
    }};
    const std::vector outlived_{error::BORROW_OUTLIVED};
    CHECK(body("let s: Shared = .new(arena.allocator()); arena.reset(); _ = s.read();") ==
          outlived_);
    CHECK(body("let s: Shared = .new(arena.allocator()); let t = s.another(); arena.reset(); "
               "_ = t.read();") == outlived_);
    CHECK(body("let s: Shared = .new(HEAP); arena.reset(); _ = s.read();").empty());
    // What outlives everything needs an allocator that does
    CHECK(body("_ = &mut arena; let s: Shared = .new(HEAP); s.detach();").empty());
    CHECK(body("let s: Shared = .new(arena.allocator()); s.detach();") ==
          std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("Two of a map's types that own memory are told apart") {
    CHECK(raised("const Pair = fn(comptime K: type, comptime V: type): type { return struct { k: "
                 "K, v: V, @[invalidates] pub const swap = fn(&mut self, v: V): V { "
                 "return builtin.mem_replace(&mut self.v, move v); }; "
                 "pub const make = fn(k: K, v: V): @This() { return .{ .k = k, .v = v }; }; }; }; "
                 "pub const run = fn(a: Alloc): void { let mut p: Pair(List, List) = "
                 ".make(.new(a), .new(a)); _ = p.swap(.new(a)); };")
              .empty());
}

TEST_CASE("`@[allocator]` goes on a struct, and `@[releases]` on a slice") {
    const auto refused{[](std::string_view source) {
        mod::memory_loader loader;
        loader.add(helpers::TEST_FILENAME, std::string{source});
        const auto         found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
        std::vector<error> codes;
        for (const auto& reported : found.errors) { codes.emplace_back(reported.get_error()); }
        return codes;
    }};
    CHECK(refused("@[allocator] pub const E = enum { a };") ==
          std::vector{error::ILLEGAL_ATTRIBUTE});
    CHECK(refused("pub const f = fn(@[releases] m: []mut u8): void { _ = m; };").empty());
    CHECK(refused("pub const f = fn(@[releases] m: &u8): void { _ = m; };") ==
          std::vector{error::ILLEGAL_ATTRIBUTE});
    CHECK(refused("pub const f = fn(@[invalidates] m: []mut u8): void { _ = m; };").empty());
    // An alias or a computed type shows what it is only later
    CHECK(refused("const Bytes = []mut u8; pub const f = fn(@[releases] m: Bytes): void { _ = m; "
                  "};")
              .empty());
    CHECK(refused("const N = i32; pub const f = fn(@[releases] m: N): void { _ = m; };") ==
          std::vector{error::ILLEGAL_ATTRIBUTE});
    CHECK(refused("pub const f = fn(@[invalidates] m: @TypeOf(0i32)): void { _ = m; };") ==
          std::vector{error::ILLEGAL_ATTRIBUTE});
}

TEST_CASE("Freeing memory is said by the signature, and ends every way to reach it") {
    CHECK(raised("pub const drop_it = fn(m: []mut u8): void { HEAP.free(m); };") ==
          std::vector{error::UNMARKED_INVALIDATES});
    CHECK(raised("pub const run = fn(): Result(void) { let s = HEAP.alloc(4)?; let f = fn(): void "
                 "|s| { HEAP.free(s); }; f(); see(s); return .ok; };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised("let mut kept: []'static u8 = \"\"; pub const run = fn(): Result(void) { let s = "
                 "HEAP.alloc(4)?; kept = s; HEAP.free(s); return .ok; };") ==
          std::vector{error::BORROW_OUTLIVED});
    // Which of two it is isn't known
    CHECK(raised("pub const run = fn(c: bool): Result(void) { let a = HEAP.alloc(4)?; let b = "
                 "HEAP.alloc(4)?; let x = if (c) a else b; let y = if (c) b else a; HEAP.free(x); "
                 "HEAP.free(y); return .ok; };")
              .empty());
    CHECK(
        raised("pub const run = fn(bad: bool): builtin.Result(i32, []u8) { let s = match "
               "(HEAP.alloc(4)) { .ok(|m|) => m, .err => return .ok(0), }; errdefer HEAP.free(s); "
               "if (bad) return .err(s); HEAP.free(s); return .ok(1); };") ==
        std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("Memory freed through what holds it is gone for whoever gave it") {
    const std::string buf{
        "const Buf = struct<'r> { mem: []'r mut u8 }; const gone = fn(a: Alloc, b: "
        "&Buf): void { a.free(b.mem); }; const kept = fn(b: &Buf): u8 { return "
        "b.mem[0]; }; "};
    const auto used{[&](std::string_view call) {
        return raised(fmt::format(
            "{}pub const run = fn(a: Alloc): Result(void) {{ let m = a.alloc(4)?; let b: Buf = "
            ".{{ .mem = m }}; {} see(m); return .ok; }};",
            buf,
            call));
    }};
    CHECK(used("gone(a, &b);") == std::vector{error::BORROW_OUTLIVED});
    CHECK(used("_ = kept(&b);").empty());
}

TEST_CASE("Memory is followed through closures, accessors and the value that holds its arena") {
    CHECK(raised("pub const run = fn(): Result(void) { let mut arena: Arena = .new(HEAP); let a = "
                 "arena.allocator(); let make = fn(): Result([]mut u8) |a| { return a.alloc(3); }; "
                 "let s = make()?; arena.reset(); see(s); return .ok; };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised("const App = struct { arena: Arena, name: List }; pub const run = fn(): void { "
                 "let mut app: App = .{ .arena = .new(HEAP), .name = .new(HEAP) }; app.name = "
                 ".new(app.arena.allocator()); app.arena.reset(); see(app.name.items); };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised("const Cell = struct { l: List, pub const get = fn(&mut self): &mut List { return "
                 "&mut self.l; }; }; pub const run = fn(): void { let mut c: Cell = .{ .l = "
                 ".new(HEAP) }; { let mut arena: Arena = .new(HEAP); *c.get() = "
                 ".new(arena.allocator()); } see(c.l.items); };") ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised("const Kept = struct { a: Alloc<'self>, items: []'self mut u8, pub const set = "
                 "fn(&mut self, a: Alloc): void { self.a = a; }; }; impl builtin.Drop for Kept { "
                 "pub const drop = fn(&mut self): void { _ = self; }; }") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(raised("const give = fn(comptime T: type, x: T): List { return move x; }; pub const run "
                 "= fn(): void { let mut arena: Arena = .new(HEAP); let l: List = "
                 ".new(arena.allocator()); let m = give(List, move l); arena.reset(); "
                 "see(m.items); };") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("What was read from a field ends with the memory it frees") {
    const auto with{[](std::string_view body) {
        return raised(fmt::format("const Held = struct<'r> {{ items: []'r mut u8, @[invalidates] "
                                  "pub const f = fn(&mut self): u8 {{ {} }}; }};",
                                  body));
    }};
    const auto ended{std::vector{error::BORROW_OUTLIVED}};
    CHECK(with("let s = self.items; HEAP.free(self.items); return s[0];") == ended);
    CHECK(with("let s = self.items; HEAP.free(s); return self.items[0];") == ended);
    CHECK(with("let s = self.items; let n = s[0]; HEAP.free(self.items); return n;").empty());
}

TEST_CASE("What was read from a field ends with the memory it owns (#1816)") {
    const auto with{[](std::string_view body) {
        return raised(fmt::format(
            "const Held = struct {{ items: []'self mut u8, more: []'self mut u8, a: Alloc<'self>, "
            "@[invalidates] pub const f = fn(&mut self): u8 {{ {} }}; }};"
            "impl builtin.Drop for Held {{ pub const drop = fn(&mut self): void {{ "
            "self.a.free(self.items); self.a.free(self.more); }}; }}",
            body));
    }};
    const auto ended{std::vector{error::BORROW_OUTLIVED}};
    CHECK(with("let s = self.items; self.a.free(self.items); self.items = &.{}; return s[0];") ==
          ended);
    CHECK(with("let s = self.items; self.a.free(s); self.items = &.{}; return s[0];") == ended);
    CHECK(
        with("let t = self.items[1..]; self.a.free(self.items); self.items = &.{}; return t[0];") ==
        ended);
    CHECK(with("let a = self.a; a.free(self.items); let n = self.items[0]; self.items = &.{}; "
               "return n;") == ended);
    CHECK(with("let s = self.items; if (s.len == 0) { self.a.free(s); self.items = &.{}; } return "
               "s[0];") == ended);
    // Another field is another allocation, and so is what is stored in its place
    CHECK(with("let s = self.more; self.a.free(self.items); self.items = &.{}; return s[0];")
              .empty());
    CHECK(with("let n = self.items[0]; self.a.free(self.items); self.items = &.{}; return n;")
              .empty());
    CHECK(with("let s = self.items; self.items = self.more; self.more = &.{}; self.a.free(s); "
               "return self.items[0];")
              .empty());
}

TEST_CASE("What a spread argument releases is gone, as when it is written out") {
    constexpr std::string_view FREE{
        "const release_fn = fn(a: Alloc, @[releases] m: []mut u8, n: i32): void "
        "{ _ = n; a.free(m); };\n"
        "pub const go = fn(a: Alloc): Result(void) { let mem = a.alloc(4)?; let copy = mem; "
        "let release = fn(@[releases] m: []mut u8, n: i32): void |a| { _ = n; a.free(m); }; "};
    const auto call{GENERATE(as<std::string_view>{},
                             "release(mem, 0);",
                             "let args = .{ mem, 0i32 }; release(args...);",
                             "let args = .{ 0i32 }; release(mem, args...);",
                             "let args = .{ mem, 0i32 }; release_fn(a, args...);",
                             "let args = .{ a, mem, 0i32 }; release_fn(args...);")};
    CAPTURE(call);
    CHECK(raised(fmt::format("{}{} see(copy); return .ok; }};", FREE, call)) ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised(fmt::format("{}see(copy); {} return .ok; }};", FREE, call)).empty());
}

} // namespace ghoti::tests
