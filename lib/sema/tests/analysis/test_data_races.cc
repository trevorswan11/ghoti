#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// A scope whose threads run until they are joined, and a slice handed out in parts
constexpr std::string_view PRELUDE{R"(
const Handle = fn<'s, 'f>(comptime R: type): type {
    return struct {
        at: ^R,
        @[releases] pub const join = fn(self): void { _ = self; };
        pub const detach = fn(self): void where 'f: 's { _ = self; };
        pub const is_finished = fn(&self): bool { return self.at == nullptr; };
    };
};
const Scope = struct<'env> {
    at: ^i32,
    pub const spawn = fn<'s, 'f>(
        &'s mut self,
        f: impl Fn(): auto,
        n: u32 = 0,
    ): Handle<'s, 'f>(i32) where @TypeOf(f): builtin.Send + 'env + 'f {
        _ = f(); _ = n;
        return .{ .at = nullptr };
    };
    // One thread runs all of these, so nothing crosses
    pub const later = fn<'s, 'f>(&'s mut self, f: impl Fn(): auto): Handle<'s, 'f>(i32) where
        @TypeOf(f): 'env + 'f { _ = f(); return .{ .at = nullptr }; };
};
@[disjoint]
const halves = fn(xs: []mut i32, at: usize): struct { []mut i32, []mut i32, } {
    return .{ xs[..at], xs[at..] };
};
const overlapping = fn(xs: []mut i32, at: usize): struct { []mut i32, []mut i32, } {
    return .{ xs[..at], xs[at..] };
};
const Parts = struct<'r> {
    left: []'r mut i32,
    @[disjoint]
    pub const next = fn(&mut self): builtin.Option([]'r mut i32) {
        if (self.left.len == 0) return .none;
        let part = self.left[..1];
        self.left = self.left[1..];
        return .some(part);
    };
};
const fill = fn(xs: []mut i32): void { for (xs) |&mut x| { x = 1; } };
const Pair = struct { a: i32, b: i32, };
let mut HITS: i32 = 0;
let LIMIT: i32 = 1;
threadlocal let mut MINE: i32 = 0;
const Locked = struct { mut n: i32, };
impl builtin.Sync for Locked {}
let GUARDED: Locked = .{ .n = 0 };
const Cell = struct { mut n: i32, };
let CELL: Cell = .{ .n = 0 };
const bump = fn(): void { HITS += 1; };
)"};

[[nodiscard]] auto warnings_of(std::string_view source) -> std::vector<sema::diagnostic> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
    std::vector<sema::diagnostic> out;
    for (const auto& reported : found.errors) { out.emplace_back(reported); }
    return out;
}

[[nodiscard]] auto codes_of(std::string_view source) -> std::vector<error> {
    std::vector<error> codes;
    for (const auto& reported : warnings_of(source)) { codes.emplace_back(reported.get_error()); }
    return codes;
}

[[nodiscard]] auto in_body(std::string_view body) -> std::string {
    return fmt::format("pub const test_body = fn(c: bool): void {{ _ = c; "
                       "let mut n = 0i32; let mut m = 0i32; _ = &mut n; _ = &mut m; "
                       "let mut xs: [4]i32 = @splat(0); _ = &mut xs; "
                       "let mut p: Pair = .{{ .a = 0, .b = 0 }}; _ = &mut p; "
                       "let mut s: Scope = .{{ .at = nullptr }}; {} }};",
                       body);
}

auto lent(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(codes_of(in_body(body)) == std::vector{error::LENT_TO_THREAD});
}

auto accepted(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(codes_of(in_body(body)).empty());
}

auto racy(std::string_view items, std::string_view body) -> void {
    CAPTURE(items, body);
    CHECK(codes_of(fmt::format("{} {}", items, in_body(body))) == std::vector{error::RACY_GLOBAL});
}

} // namespace

TEST_CASE("What a thread may write is lent to it") {
    lent("_ = s.spawn(fn(): void |&mut n| { n += 1; }); "
         "_ = s.spawn(fn(): void |&mut n| { n += 1; });");
    lent("for (0..2) |_| { _ = s.spawn(fn(): void |&mut n| { n += 1; }); }");
    lent("_ = s.spawn(fn(): void |&mut n| { n += 1; }); m = n;");
    lent("_ = s.spawn(fn(): void |&mut n| { n += 1; }); fill(xs[..]); n = 2;");
    // A copy out of a reference reads what it refers to
    lent("let r = &mut n; _ = s.spawn(fn(): void |&mut n| { n += 1; }); let v: i32 = r; _ = v;");
    lent("_ = s.spawn(fn(): void |&n| { _ = n; }); n = 2;");
    lent("let r = &mut n; _ = s.spawn(fn(): void |mut r| { r += 1; }); n = 2;");
    // By a closure that runs here
    lent("let add = fn(): void |&mut n| { n += 1; }; "
         "_ = s.spawn(fn(): void |&mut n| { n += 1; }); add();");
    // With the default written, which no wrapper stands in for
    lent("_ = s.spawn(fn(): void |&mut n| { n += 1; }, 1); n = 2;");
    accepted("_ = s.spawn(fn(): void |&mut n| { n += 1; }); "
             "_ = s.spawn(fn(): void |&mut m| { m += 1; });");
    accepted("let r = &mut n; let t = s.spawn(fn(): void |&mut n| { n += 1; }); t.join(); "
             "let v: i32 = r; _ = v;");
    accepted("for (0..2) |_| { _ = s.spawn(fn(): void |&n| { _ = n; }); } m = n;");
}

TEST_CASE("Only what crosses a `Send` bound is lent") {
    accepted("_ = s.later(fn(): void |&mut n| { n += 1; }); "
             "_ = s.later(fn(): void |&mut n| { n += 1; }); n = 2;");
    CHECK(codes_of(in_body("_ = s.later(fn(): void { HITS += 1; }); HITS += 1;")).empty());
}

TEST_CASE("Joining a thread gives back what it was lent") {
    accepted("let t = s.spawn(fn(): void |&mut n| { n += 1; }); t.join(); n = 2; "
             "_ = s.spawn(fn(): void |&mut n| { n += 1; });");
    accepted("for (0..2) |_| { let t = s.spawn(fn(): void |&mut n| { n += 1; }); t.join(); }");
    lent("let t = s.spawn(fn(): void |&mut n| { n += 1; }); if (c) t.join(); n = 2;");
    lent("let t = s.spawn(fn(): void |&mut n| { n += 1; }); if (t.is_finished()) n = 2; t.join();");
    // Letting the handle go isn't waiting for it
    lent("let t = s.spawn(fn(): void |&mut n| { n += 1; }); t.detach(); n = 2;");
}

TEST_CASE("Places that don't overlap are lent apart") {
    accepted("let a = &mut p.a; _ = s.spawn(fn(): void |mut a| { a = 1; }); p.b = 2;");
    lent("let a = &mut p.a; _ = s.spawn(fn(): void |mut a| { a = 1; }); p.a = 2;");
    lent("let a = &mut p.a; _ = s.spawn(fn(): void |mut a| { a = 1; }); p = .{ .a = 0, .b = 0 };");
    accepted("let a = &mut xs[0]; let b = &mut xs[1]; _ = s.spawn(fn(): void |mut a| { a = 1; }); "
             "_ = s.spawn(fn(): void |mut b| { b = 1; }); xs[2] = 4;");
    lent("let a = &mut xs[0]; _ = s.spawn(fn(): void |mut a| { a = 1; }); xs[0] = 2;");
    lent("for (0..2) |i| { let a = &mut xs[i]; _ = s.spawn(fn(): void |mut a| { a = 1; }); }");
    // The same behind a slice, and in a parameter
    accepted("let v: []mut i32 = xs[..]; let a = &mut v[0]; let b = &mut v[1]; "
             "_ = s.spawn(fn(): void |mut a| { a = 1; }); "
             "_ = s.spawn(fn(): void |mut b| { b = 1; });");
    const auto in_parameter{[](std::string_view place) {
        return codes_of(fmt::format(
            "pub const both = fn<'e>(s: &mut Scope<'e>, xs: []'e mut i32): void {{ "
            "let a = &mut xs[0]; let b = &mut xs[1]; _ = s.spawn(fn(): void |mut a| {{ a = 1; }}); "
            "_ = s.spawn(fn(): void |mut b| {{ b = 1; }}); xs[{}] = 4; }};",
            place));
    }};
    CHECK(in_parameter("2").empty());
    CHECK(in_parameter("1") == std::vector{error::LENT_TO_THREAD});
    // What a value holds a borrow of isn't the value
    CHECK(codes_of("const Held = struct<'e> { at: &'e i32, n: i32 }; "
                   "pub const run = fn<'e>(s: &mut Scope<'e>, h: &mut Held<'e>): void { "
                   "let at = h.at; _ = s.spawn(fn(): void |at| { _ = at; }); h.n = 1; };")
              .empty());
    // Each turn has an item of its own
    accepted("for (xs) |&mut x| { _ = s.spawn(fn(): void |mut x| { x = 1; }); }");
    lent("for (xs) |&mut x| { _ = s.spawn(fn(): void |mut x| { x = 1; }); } xs[0] = 2;");
}

TEST_CASE("What a `@[disjoint]` function gives never overlaps") {
    accepted("let .{ |l|, |r| } = halves(xs[..], 2); _ = s.spawn(fn(): void |l| { fill(l); }); "
             "_ = s.spawn(fn(): void |r| { fill(r); });");
    lent("let .{ |l|, |r| } = halves(xs[..], 2); _ = s.spawn(fn(): void |l| { fill(l); }); "
         "fill(r); fill(l);");
    lent("let .{ |l|, |r| } = halves(xs[..], 2); _ = r; _ = s.spawn(fn(): void |l| { fill(l); }); "
         "xs[0] = 2;");
    lent("let .{ |l|, |r| } = overlapping(xs[..], 2); _ = s.spawn(fn(): void |l| { fill(l); }); "
         "_ = s.spawn(fn(): void |r| { fill(r); });");
    // From one call to the next on the same iterator
    accepted("let mut it: Parts = .{ .left = xs[..] }; "
             "while (it.next()) |part| { _ = s.spawn(fn(): void |part| { fill(part); }); }");
    lent("let mut it: Parts = .{ .left = xs[..] }; "
         "while (it.next()) |part| { _ = s.spawn(fn(): void |part| { fill(part); }); } xs[0] = 2;");
}

TEST_CASE("A thread reaches no global that another may change") {
    racy("", "_ = s.spawn(bump);");
    racy("", "_ = s.spawn(fn(): void { HITS += 1; });");
    racy("", "_ = s.spawn(fn(): void { _ = CELL.n; });");
    racy("const twice = fn(): void { bump(); bump(); };", "_ = s.spawn(fn(): void { twice(); });");
    racy("const down = fn(k: i32): void { if (k == 0) return; bump(); down(k - 1); };",
         "_ = s.spawn(fn(): void { down(3); });");
    racy("const each = fn(f: impl Fn(): void): void { f(); };",
         "_ = s.spawn(fn(): void { each(bump); });");
    racy("", "let add = fn(): void |n| { HITS += n; }; _ = s.spawn(fn(): void |add| { add(); });");
    // By a drop, which nothing in the body names
    racy("const Counted = struct { n: i32, }; impl builtin.Drop for Counted { "
         "pub const drop = fn(&mut self): void { HITS += self.n; }; }",
         "_ = s.spawn(fn(): void { let d: Counted = .{ .n = 1 }; _ = &d; });");

    accepted("_ = s.spawn(fn(): void { MINE += 1; });");
    accepted("_ = s.spawn(fn(): i32 { return LIMIT + GUARDED.n; });");
    accepted("bump(); HITS = 2;");
    // Where one is, and what is done through it is unchecked
    accepted("_ = s.spawn(fn(): void { *^mut HITS = 1; });");
}

TEST_CASE("The calls that led to a global are listed") {
    const auto warnings{warnings_of(fmt::format("const twice = fn(): void {{ bump(); }}; {}",
                                                in_body("_ = s.spawn(fn(): void { twice(); });")))};
    REQUIRE(warnings.size() == 1);
    CHECK(warnings.front().get_error() == error::RACY_GLOBAL);
    // The use, the call of `bump` and the call of `twice`
    CHECK(warnings.front().get_notes().size() == 3);
}

TEST_CASE("A closure's own captures are followed to the threads it starts") {
    lent("let r = &mut n; let go = fn(): void |&mut s, mut r| { _ = s.spawn(fn(): void |mut r| { r "
         "+= 1; "
         "}); r = 4; }; go();");
    lent("let v = xs[..]; let go = fn(): void |&mut s, v| { _ = s.spawn(fn(): void |v| { v[0] += "
         "1; }); "
         "_ = s.spawn(fn(): void |v| { v[0] += 1; }); }; go();");
}

TEST_CASE("What a function leaves with a thread stays lent after its call") {
    const std::string_view go{"const go = fn<'e>(s: &mut Scope<'e>, n: &'e mut i32): void { "
                              "_ = s.spawn(fn(): void |mut n| { n += 1; }); };"};
    CHECK(codes_of(fmt::format("{} {}", go, in_body("go(&mut s, &mut n); go(&mut s, &mut n);"))) ==
          std::vector{error::LENT_TO_THREAD});
    CHECK(codes_of(fmt::format("{} {}", go, in_body("go(&mut s, &mut n); go(&mut s, &mut m);")))
              .empty());
    lent("let go = fn(): void |&mut s, &mut n| { _ = s.spawn(fn(): void |&mut n| { n += 1; }); }; "
         "go(); "
         "n = 3;");
}

TEST_CASE("A value that holds a borrow uses it wherever it is given or called on") {
    const std::string_view held{"const Counter = struct<'r> { at: &'r mut i32, pub const bump = "
                                "fn(&self): void { *self.at += 1; }; pub const get = fn(self): i32 "
                                "{ return *self.at; }; }; const poke = fn(h: Counter): void { "
                                "h.bump(); };"};
    const auto             with{[&](std::string_view use) {
        return codes_of(fmt::format(
            "{} {}",
            held,
            in_body(fmt::format("let h: Counter = .{{ .at = &mut n }}; _ = s.spawn(fn(): void |h| "
                                "{{ h.bump(); }}); {}",
                                use))));
    }};
    CHECK(with("h.bump();") == std::vector{error::LENT_TO_THREAD});
    CHECK(with("poke(h);") == std::vector{error::LENT_TO_THREAD});
    // Only a method marked `@[releases]` waits for the thread
    CHECK(with("_ = h.get();") == std::vector{error::LENT_TO_THREAD});
    CHECK(with("m = 1;").empty());
}

TEST_CASE("Joining one of several threads gives back nothing, and joining each gives back all") {
    lent("let a = s.spawn(fn(): void |&mut n| { n += 1; }); let b = s.spawn(fn(): void |&mut m| { "
         "m += 1; }); let one = if (c) a else b; one.join(); m = 2;");
    // A loop that may not run waits for nothing that comes from outside it
    lent("let t = s.spawn(fn(): void |&mut n| { n += 1; }); for (0..@intFromBool(usize, c)) |_| { "
         "t.join(); } n = 2;");
    // Nor does one that a shorter iterable beside the handles may stop
    lent("let t = s.spawn(fn(): void |&mut n| { n += 1; }); let hs: [1]@TypeOf(t) = .{t}; for (hs, "
         "0..@intFromBool(usize, c)) |h, _| { h.join(); } n = 2;");
}

TEST_CASE("A function that lends what a holder borrows to a thread leaves it lent") {
    const std::string declared{
        "const Count = struct<'c> { n: &'c mut i32 }; const start = fn<'e>(s: &mut Scope<'e>, c: "
        "Count<'e>): void { _ = s.spawn(fn(): void |c| { c.n += 1; }); }; const look = fn<'e>(s: "
        "&mut Scope<'e>, c: &'e i32): void { _ = s.spawn(fn(): void |c| { _ = c; }); }; "};
    CHECK(codes_of(declared + in_body("start(&mut s, .{ .n = &mut n }); n = 2;")) ==
          std::vector{error::LENT_TO_THREAD});
    CHECK(codes_of(declared + in_body("start(&mut s, .{ .n = &mut n }); m = 2;")).empty());
    CHECK(codes_of(declared + in_body("look(&mut s, &n); look(&mut s, &n);")).empty());
}

TEST_CASE("A loop that nothing stops early waits for every handle it walks") {
    const std::string_view beside{GENERATE("hs, 0..", "hs, [2]i32{ 1, 2 }")};
    accepted(fmt::format("let t = s.spawn(fn(): void |&mut n| {{ n += 1; }}); let hs: "
                         "[1]@TypeOf(t) = .{{t}}; for ({}) |h, _| {{ h.join(); }} n = 2;",
                         beside));
}

TEST_CASE("Walking the same items again hands out the same parts") {
    lent(
        "let v = xs[..]; for (0..2) |_| { for (v) |&mut x| { _ = s.spawn(fn(): void |mut x| { x += "
        "1; }); } }");
    lent("let first: Parts = .{ .left = xs[..] }; for (0..2) |_| { let mut it = first; while "
         "(it.next()) |part| { _ = s.spawn(fn(): void |part| { part[0] += 1; }); } }");
}

TEST_CASE("Giving a guard another value goes around it") {
    racy("let mut WHOLE: Locked = .{ .n = 0 };",
         "_ = s.spawn(fn(): void { WHOLE = .{ .n = 1 }; });");
    CHECK(codes_of(fmt::format("let mut WHOLE: Locked = .{{ .n = 0 }}; {}",
                               in_body("_ = s.spawn(fn(): void { _ = &WHOLE; });")))
              .empty());
}

TEST_CASE("A thread that couldn't be started was lent nothing") {
    const std::string_view starts{
        "const start = fn<'s, 'e, 'f>(s: &'s mut Scope<'e>, f: impl Fn(): auto): "
        "builtin.Option(Handle<'s, 'f>(i32)) where @TypeOf(f): builtin.Send + 'e + 'f { "
        "return .some(s.spawn(f)); };"};
    const auto with{
        [&](std::string_view use) { return codes_of(fmt::format("{} {}", starts, in_body(use))); }};
    CHECK(
        with("if (start(&mut s, fn(): void |&mut n| { n += 1; })) |t| { t.join(); n = 1; } else { "
             "n = 5; }")
            .empty());
    CHECK(with("match (start(&mut s, fn(): void |&mut n| { n += 1; })) { .some(|t|) => t.join(), "
               ".none => { n = 4; }, }")
              .empty());
    CHECK(with("if (start(&mut s, fn(): void |&mut n| { n += 1; })) |t| { n = 1; t.join(); }") ==
          std::vector{error::LENT_TO_THREAD});
    // One that the failure carries is still running
    CHECK(
        with(
            "let t = s.spawn(fn(): void |&mut n| { n += 1; }); let r: builtin.Result(void, "
            "@TypeOf(t)) = .err(t); match (r) { .err(|h|) => { n = 2; h.join(); }, .ok => {}, }") ==
        std::vector{error::LENT_TO_THREAD});
}

TEST_CASE("A capture is named by its own name") {
    const auto found{warnings_of(in_body("let go = fn(): void |&mut s, &mut n| { _ = s.spawn(fn(): "
                                         "void |&mut n| { n += 1; }); n = 4; }; "
                                         "go();"))};
    REQUIRE(found.size() == 1);
    CHECK(found.front().get_message()->starts_with("`n` is lent to another thread"));
}

} // namespace ghoti::tests
