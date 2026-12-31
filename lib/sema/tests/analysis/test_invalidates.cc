#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(
const List = fn(comptime T: type): type {
    return struct {
        items: []'self mut T,
        pub const new = fn(): @This() { return .{ .items = &.{} }; };
        @[invalidates] pub const push = fn(&mut self, item: T): void { _ = item; _ = self; };
        @[invalidates] pub const append = fn(&mut self, all: []T): void { _ = all; _ = self; };
        pub const push_assume = fn(&mut self, item: T): void { _ = item; _ = self; };
        pub const get = fn(&mut? self, i: usize): &mut? T { return &mut? self.items[i]; };
        pub const same = fn(&mut self): &mut @This() { return self; };
        pub const iter = fn<'l>(&'l self): Iter<'l>(T) { return .{ .rest = self.items }; };
    };
};
const Iter = fn<'l>(comptime T: type): type {
    return struct {
        rest: []'l T,
        pub const next = fn(&mut self): builtin.Option(T) { _ = self; return .none; };
    };
};
impl(T: type) builtin.Drop for List(T) { pub const drop = fn(&mut self): void { _ = self; }; }
const Ints = List(i32);
const sum = fn(s: []i32): i32 { return s[0]; };
)"};

[[nodiscard]] auto analyzed(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{source});
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {});
}

[[nodiscard]] auto raised(std::string_view declared, std::string_view body) -> std::vector<error> {
    const auto         source{fmt::format(
        "{}{}\npub const f = fn(on: bool): void {{ _ = on; {} }};\n", PRELUDE, declared, body)};
    const auto         found{analyzed(source)};
    std::vector<error> out;
    for (const auto& d : found.errors) { out.emplace_back(d.get_error()); }
    return out;
}

auto outlived(std::string_view body, std::string_view declared = "") -> void {
    CAPTURE(body, declared);
    CHECK(raised(declared, body) == std::vector{error::BORROW_OUTLIVED});
}

auto accepted(std::string_view body, std::string_view declared = "") -> void {
    CAPTURE(body, declared);
    CHECK(raised(declared, body).empty());
}

} // namespace

TEST_CASE("What a value holds isn't borrowed past a call that may move it") {
    outlived("let mut l: Ints = .new(); let s = l.items; l.push(1); _ = sum(s);");
    outlived("let mut l: Ints = .new(); let e = l.get(0); l.push(1); _ = *e + 1;");
    outlived("let mut l: Ints = .new(); let e = &l.items[0]; l.push(1); _ = *e + 1;");
    outlived("let mut l: Ints = .new(); let s = l.items[1..]; l.push(1); _ = sum(s);");
    // Under any name the value has
    outlived("let mut l: Ints = .new(); let p = &l; let s = p.items; l.push(1); _ = sum(s);");
    outlived("let mut l: Ints = .new(); let p = &mut l; let s = p.items; p.push(1); _ = sum(s);");
    outlived("let mut l: Ints = .new(); let p = &mut l; let s = l.items; p.push(1); _ = sum(s);");
    outlived("let mut l: Ints = .new(); let s = l.items; l.same().push(1); l.push(1); _ = sum(s);");
    // On one path, or in the turn before
    outlived("let mut l: Ints = .new(); let s = l.items; if (on) { l.push(1); } _ = sum(s);");
    outlived("let mut l: Ints = .new(); let mut s = l.items; loop { _ = sum(s); s = l.items; "
             "l.push(1); if (on) break; }");
    outlived("let mut l: Ints = .new(); let s = l.items; defer { _ = sum(s); } l.push(1);");
    // The call is given what it ends
    outlived("let mut l: Ints = .new(); l.append(l.items);");
    outlived("let mut l: Ints = .new(); let s = l.items; l = .new(); _ = sum(s);");
}

TEST_CASE("A call that takes its type from where it goes is checked as the one it resolves to") {
    constexpr std::string_view PLAIN{R"(
const Plain = struct {
    x: u8,
    pub const new = fn(l: &mut Ints): builtin.Result(Plain, u8) { _ = l; return .ok(.{ .x = 0 }); };
    pub const grown = fn(@[invalidates] l: &mut Ints): builtin.Result(Plain, u8) {
        l.push(1);
        return .ok(.{ .x = 0 });
    };
};
)"};
    const auto                 using_it{[&](std::string_view made) {
        return raised(fmt::format("{}pub const g = fn(@[invalidates] l: &mut Ints): "
                                  "builtin.Result(i32, u8) {{ "
                                  "let s = l.items; let p: Plain = {}; _ = p; return .ok(sum(s)); "
                                  "}};\n",
                                  PLAIN,
                                  made),
                      "");
    }};
    CHECK(using_it("Plain.new(l)?").empty());
    CHECK(using_it(".new(l)?").empty());
    CHECK(using_it(".new(l)!").empty());
    CHECK(using_it("Plain.grown(l)?") == std::vector{error::BORROW_OUTLIVED});
    CHECK(using_it(".grown(l)?") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A drop that uses what ended says so, and names only what was written") {
    const auto found{analyzed(fmt::format("{}{}",
                                          PRELUDE,
                                          "const Held = struct<'h> { rest: []'h mut i32 };\n"
                                          "impl builtin.Drop for Held { pub const drop = fn(&mut "
                                          "self): void { self.rest[0] = 1; }; }\n"
                                          "pub const f = fn(@[invalidates] l: &mut Ints): void {\n"
                                          "    let held: Held = .{ .rest = l.items };\n"
                                          "    l.push(1);\n"
                                          "};\n"))};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors.begin()
              ->get_message()
              .value_or(std::string{})
              .starts_with("Dropping `held` uses a borrow of what `l` holds, after a call"));
}

TEST_CASE("The length of a slice behind a borrow is read through it") {
    constexpr std::string_view NAMES{
        "const Names = List([]u8);\n"
        "const Slot = union(enum) { text: []'static u8, num: usize };\n"
        "const Holder = struct<'h> { s: &'h []'h u8 };\n"};
    constexpr std::string_view FIRST{"let mut l: Names = .new(); let r = &l.items[0]; "};
    outlived(fmt::format("{}l.push(\"b\"[..]); _ = r.len;", FIRST), NAMES);
    outlived(fmt::format("{}l.push(\"b\"[..]); _ = r.len + 1;", FIRST), NAMES);
    outlived(fmt::format("{}if (on) l.push(\"b\"[..]); _ = r.len;", FIRST), NAMES);
    outlived(fmt::format("{}let n = r; l.push(\"b\"[..]); _ = n.len;", FIRST), NAMES);
    outlived(fmt::format("{}let h: Holder = .{{ .s = r }}; l.push(\"b\"[..]); _ = h.s.len;", FIRST),
             NAMES);
    outlived(fmt::format("{}let mut n = r; l.push(\"b\"[..]); _ = n.len;", FIRST), NAMES);
    outlived("let mut l: Names = .new(); let r = &mut l.items[0]; l.push(\"b\"[..]); _ = r.len;",
             NAMES);
    outlived("let mut u: Slot = .{ .text = \"a\" }; match (u) { .text(|&mut t|) => { "
             "u = .{ .num = 7 }; _ = t.len; }, .num => {} }",
             NAMES);
    outlived(
        "let mut k: builtin.Option(&[]u8) = .none; { let s: []u8 = \"b\"[..]; k = .some(&s); } "
        "if (k) |p| { _ = p.len; }",
        NAMES);

    // Before it ends, and one that is in the slice itself, which goes on being there
    accepted(fmt::format("{}_ = r.len; l.push(\"b\"[..]);", FIRST), NAMES);
    accepted("let mut l: Names = .new(); let s = l.items; l.push(\"b\"[..]); _ = s.len;", NAMES);
    // An array's is known from its type
    accepted("let mut l: List([3]u8) = .new(); let r = &l.items[0]; l.push(.{ 1, 2, 3 }); "
             "_ = r.len;",
             NAMES);
}

TEST_CASE("What is borrowed again, or from elsewhere, is still good after the call") {
    accepted("let mut l: Ints = .new(); let p = &l; l.push(1); _ = sum(p.items);");
    accepted("let mut l: Ints = .new(); let mut s = l.items; l.push(1); s = l.items; _ = sum(s);");
    accepted("let mut l: Ints = .new(); let s = l.items; l.push_assume(1); _ = sum(s);");
    accepted("let mut l: Ints = .new(); let same = l.same(); same.push(1); same.push(2);");
    accepted("let mut l: Ints = .new(); let n = l.items[0]; l.push(n); _ = n + 1;");
    accepted("let mut a: Ints = .new(); let mut b: Ints = .new(); let s = a.items; b.push(1); "
             "_ = sum(s);");
    accepted("let mut p = Two{ .a = .new(), .b = .new() }; let s = p.a.items; p.b.push(1); "
             "_ = sum(s);",
             "const Two = struct { a: Ints, b: Ints };");
    // What the items borrow is no part of the list
    accepted("let mut l: List([]u8) = .new(); let s = l.items[0]; l.push(\"a\"); _ = s.len; "
             "let t = s; _ = t;");
    accepted("let mut l: Ints = .new(); let s = l.items; if (on) { l.push(1); return; } "
             "_ = sum(s);");
}

TEST_CASE("Growing an item of a list leaves the list's own memory where it is") {
    accepted("let mut g: List(Ints) = .new(); let row = g.get(0); row.push(1); row.push(2); "
             "_ = sum(row.items);");
    accepted("let mut g: List(Ints) = .new(); let rows = g.items; g.items[0].push(1); "
             "let r = rows; _ = r;");
    outlived("let mut g: List(Ints) = .new(); let row = g.get(0); let s = row.items; "
             "row.push(1); _ = sum(s);");
    outlived("let mut g: List(Ints) = .new(); let row = g.get(0); g.push(.new()); row.push(1);");
}

TEST_CASE("A loop reads what it walks over at each turn") {
    outlived("let mut l: Ints = .new(); for (l.items) |x| { l.push(x); }");
    outlived("let mut l: Ints = .new(); let mut it = l.iter(); _ = it.next(); l.push(1); "
             "_ = it.next();");
    accepted("let mut l: Ints = .new(); for (l.items) |x| { if (x > 1) { l.push(x); break; } }");
}

TEST_CASE("A call waiting for its type is told apart from the one it is given to") {
    outlived("let mut l: List(Ints) = .new(); let s = l.items; l.push(.new()); let t = s; _ = t;");
}

TEST_CASE("A closure or a future may move what it was lent to write") {
    outlived("let mut l: Ints = .new(); let add = fn(): void |&mut l| { l.push(1); }; "
             "let s = l.items; add(); _ = sum(s);");
    outlived("let mut l: Ints = .new(); let s = l.items; run(fn(): void |&mut l| { l.push(1); }); "
             "_ = sum(s);",
             "const run = fn(g: impl Fn(): void): void { g(); };");
    // A future's body may run at any time until it is awaited
    CHECK(raised("const more = async fn(@[invalidates] l: &mut Ints): void { l.push(1); }; "
                 "pub const g = async fn(): void { let mut l: Ints = .new(); "
                 "let later = more(&mut l); let s = l.items; later.await; _ = sum(s); };",
                 "") == std::vector{error::BORROW_OUTLIVED});
    accepted("",
             "const more = async fn(@[invalidates] l: &mut Ints): void { l.push(1); }; "
             "pub const g = async fn(): void { let mut l: Ints = .new(); more(&mut l).await; "
             "_ = sum(l.items); };");
    accepted("let mut l: Ints = .new(); let mut n = 0i32; let add = fn(): void |&mut n| { n += 1; "
             "}; let s = l.items; add(); _ = sum(s) + n;");
}

TEST_CASE("A value that writes through a borrow moves what that borrow reaches") {
    constexpr std::string_view WRITER{
        "const Writer = struct<'w> { to: &'w mut Ints, "
        "@[invalidates] pub const put = fn(&mut self): void { self.to.push(1); }; };"};
    outlived("let mut l: Ints = .new(); let mut w = Writer{ .to = &mut l }; let s = l.items; "
             "w.put(); _ = sum(s);",
             WRITER);
    accepted("let mut l: Ints = .new(); let mut w = Writer{ .to = &mut l }; w.put(); w.put();",
             WRITER);
    // One that is released has only its own contents to let go of
    accepted("let mut l: Ints = .new(); let mut h = Holder{ .to = &mut l }; let s = l.items; "
             "h.end(); _ = sum(s);",
             "const Holder = struct<'w> { to: &'w mut Ints, "
             "@[releases] pub const end = fn(&mut self): void { _ = self; }; };");
}

TEST_CASE("A function that moves what its own argument holds has to say so") {
    const auto unmarked{[](std::string_view declared) {
        CAPTURE(declared);
        CHECK(raised(declared, "") == std::vector{error::UNMARKED_INVALIDATES});
    }};
    unmarked("pub const g = fn(l: &mut Ints): void { l.push(1); l.push(2); };");
    unmarked("pub const W = struct { l: Ints, pub const g = fn(&mut self): void { "
             "self.l.push(1); }; };");
    unmarked("pub const g = fn(l: &mut List(Ints)): void { l.items[0].push(1); };");
    unmarked("pub const W = struct { l: Ints, pub const g = fn(&mut self): void { "
             "self.l = .new(); }; };");
    accepted("", "pub const g = fn(@[invalidates] l: &mut Ints): void { l.push(1); };");
    accepted("", "pub const g = fn(l: Ints): void { let mut m = move l; m.push(1); };");
    // The list belongs to someone else, whom this function can't speak for
    accepted("",
             "pub const W = struct<'w> { l: &'w mut Ints, pub const g = fn(&mut self): void { "
             "self.l.push(1); }; };");
    accepted("", "pub const g = fn(l: ^mut Ints): void { l.push(1); };");
}

TEST_CASE("The fix for an unmarked function writes the mark where it goes") {
    const std::string_view declared{
        GENERATE("pub const g = fn(n: i32, l: &mut Ints): void { l.push(n); };",
                 "pub const W = struct { l: Ints, pub const g = fn(&mut self): void { "
                 "self.l.push(1); }; };")};
    const auto source{fmt::format("{}{}\n", PRELUDE, declared)};
    const auto found{analyzed(source)};
    const auto at{std::ranges::find_if(
        found.errors, [](const auto& d) { return d.get_error() == error::UNMARKED_INVALIDATES; })};
    REQUIRE(at != found.errors.end());
    REQUIRE(at->get_fixes().size() == 1);
    const auto fixed{helpers::edited(source, at->get_fixes()[0].edits)};
    CAPTURE(fixed);
    const auto after{analyzed(fixed)};
    CHECK(after.errors.empty());
}

TEST_CASE("A call through an interface may change what it is made on, whatever an impl does") {
    const std::string unmarked{
        "const Grows = interface { pub const grow = fn(&mut self): void; "
        "pub const twice = fn(&mut self): void { self.grow(); self.grow(); }; }; "
        "impl Grows for Ints { @[invalidates] pub const grow = fn(&mut self): void { "
        "self.push(1); }; } const Still = struct { n: []'self mut i32 }; impl builtin.Drop for "
        "Still { pub const drop = fn(&mut self): void { _ = self; }; } impl Grows for Still { pub "
        "const grow = fn(&mut self): void { _ = self; }; } "};
    accepted("", unmarked);
    outlived("let mut l: Ints = .new(); let s = l.items; let d: &mut dyn Grows = &mut l; "
             "d.grow(); _ = sum(s);",
             unmarked);
    outlived("let mut l: Ints = .new(); let s = l.items; l.twice(); _ = sum(s);", unmarked);
    outlived("let mut l: Ints = .new(); let s = l.items; twice(&mut l); _ = sum(s);",
             unmarked + "const twice = fn(g: &mut impl Grows): void { g.grow(); };");
    // An impl's own method is known to leave it alone
    accepted("let mut l: Still = .{ .n = &.{} }; let s = l.n; l.grow(); _ = sum(s);", unmarked);
    CHECK(raised("const Fills = interface { pub const fill = fn(&self, into: &mut Ints): void; }; "
                 "impl Fills for i32 { pub const fill = fn(&self, @[invalidates] into: &mut Ints): "
                 "void { into.push(*self); }; }",
                 "") == std::vector{error::UNMARKED_INVALIDATES});
    // What the interface says holds for each impl, and for a call that only knows the interface
    const std::string marked{"const Grows = interface { @[invalidates] pub const grow = "
                             "fn(&mut self): void; }; impl Grows for Ints { pub const grow = "
                             "fn(&mut self): void { self.push(1); }; } "};
    accepted("", marked);
    outlived("let mut l: Ints = .new(); let s = l.items; l.grow(); _ = sum(s);", marked);
    outlived("let mut l: Ints = .new(); let s = l.items; let d: &mut dyn Grows = &mut l; "
             "d.grow(); _ = sum(s);",
             marked);
    outlived("let mut l: Ints = .new(); let s = l.items; twice(&mut l); _ = sum(s);",
             marked + "const twice = fn(@[invalidates] g: &mut impl Grows): void { g.grow(); };");
}

TEST_CASE("The mark goes on a method, or on what is still the caller's") {
    const std::string_view source{
        GENERATE("pub const f = fn(@[invalidates] x: i32): void { _ = x; };",
                 "pub const f = fn(@[invalidates] x: &i32): void { _ = x; };",
                 "const f = fn(@[invalidates] xs: auto...): void { _ = xs; }; pub const g = fn(): "
                 "void { f(1, 2); };",
                 "const f = fn(@[releases] xs: auto...): void { _ = xs; }; pub const g = fn(x: "
                 "&i32): void { f(x); };",
                 // What an `auto` is shows at the call
                 "const f = fn(@[releases] x: auto): void { _ = x; }; pub const g = fn(): void { "
                 "f(1i32); };")};
    CAPTURE(source);
    CHECK(helpers::raised(source, error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("An `auto` parameter may be marked, for what it is given (#1729)") {
    const std::string_view source{R"(
        const f = fn(@[releases] xs: auto): void { _ = xs.len; };
        pub const g = fn(xs: []mut u8): u8 { let s = xs[0..1]; f(xs); return s[0]; };
    )"};
    CHECK(helpers::raised(source, error::BORROW_OUTLIVED));
    CHECK_FALSE(helpers::raised(R"(
        const f = fn(@[releases] xs: auto): void { _ = xs.len; };
        pub const g = fn(xs: []mut u8): void { f(xs); };
    )",
                                error::ILLEGAL_ATTRIBUTE));
}

TEST_CASE("A marked pack ends borrows of what it can change, beside what it can't") {
    const std::string_view declared{
        "const grow = fn(@[invalidates] xs: auto...): void { _ = xs; };"};
    const std::string_view made{"let mut l: Ints = .new(); let k: Ints = .new(); "};
    outlived(fmt::format("{}let s = l.items; grow(&k, &mut l); _ = sum(s);", made), declared);
    accepted(fmt::format("{}let s = k.items; grow(&k, &mut l); _ = sum(s);", made), declared);
}

TEST_CASE("What a call picked from a value goes when any such part of it may move") {
    const std::string held{"const Held = struct { l: Ints, n: List(u8), pub const list = "
                           "fn(&mut self): &mut Ints { return &mut self.l; }; pub const bytes = "
                           "fn(&mut self): &mut List(u8) { return &mut self.n; }; }; "};
    const std::string_view made{"let mut h: Held = .{ .l = .new(), .n = .new() }; "};
    outlived(fmt::format("{}let s = h.list().items; h.list().push(1); _ = sum(s);", made), held);
    outlived(fmt::format("{}let s = h.l.items; h.list().push(1); _ = sum(s);", made), held);
    outlived(fmt::format("{}let s = h.list().items; h.l.push(1); _ = sum(s);", made), held);
    accepted(fmt::format("{}let s = h.list().items; h.bytes().push(1); _ = sum(s);", made), held);
    accepted(fmt::format("{}let s = h.l.items; h.bytes().push(1); _ = sum(s);", made), held);
}

TEST_CASE("A closure ends what it changes, by any name, and nothing else") {
    const auto called{[](std::string_view body) {
        return fmt::format("let mut l: Ints = .new(); let s = l.items; let g = fn(): void |&mut l| "
                           "{{ {} }}; g(); _ = sum(s);",
                           body);
    }};
    outlived(called("l.push(1);"));
    outlived(called("l = .new();"));
    outlived(called("let r = &mut l; r.push(1);"));
    accepted(called("l.push_assume(1);"));
}

TEST_CASE("A function known only by its type may change what it is lent") {
    const std::string grow{"const grow = fn(@[invalidates] x: &mut Ints): void { x.push(1); }; "};
    outlived("let mut l: Ints = .new(); let s = l.items; let g: fn(x: &mut Ints): void = grow; "
             "g(&mut l); _ = sum(s);",
             grow);
    CHECK(raised(grow + "const S = struct { g: fn(x: &mut Ints): void }; pub const by = fn(s: &S, "
                        "x: &mut Ints): void { s.g(x); };",
                 "") == std::vector{error::UNMARKED_INVALIDATES});
    accepted("let mut l: Ints = .new(); let s = l.items; let g: fn(x: &Ints): void = see; "
             "g(&l); _ = sum(s);",
             "const see = fn(x: &Ints): void { _ = x; };");
}

TEST_CASE("Items of a slice, values of a pack and generic holders are changed through too") {
    CHECK(raised("pub const each = fn(ls: []mut Ints): void { ls[0].push(1); };", "") ==
          std::vector{error::UNMARKED_INVALIDATES});
    outlived("let mut ls: [1]Ints = .{ .new() }; let s = ls[0].items; each(ls[..]); _ = sum(s);",
             "const each = fn(@[invalidates] ls: []mut Ints): void { ls[0].push(1); };");
    outlived("let mut l: Ints = .new(); let s = l.items; each(1, &mut l); _ = sum(s);",
             "const each = fn(n: i32, args...): void { _ = n; args[0].push(1); };");
    outlived("let mut l: Ints = .new(); let s = l.items; let mut w: W(&mut Ints) = .{ .to = &mut l "
             "}; w.put(); _ = sum(s);",
             "const W = fn(comptime T: type): type { return struct { to: T, @[invalidates] pub "
             "const put = fn(&mut self): void { self.to.push(1); }; }; };");
    outlived("let mut l: Ints = .new(); let s = l.items; let mut ws = [1]W{ .{ .to = &mut l } }; "
             "put_all(&mut ws); _ = sum(s);",
             "const W = struct<'r> { to: &'r mut Ints, @[invalidates] pub const put = "
             "fn(&mut self): void { self.to.push(1); }; }; const put_all = "
             "fn(@[invalidates] ws: &mut [1]W): void { ws[0].put(); };");
}

TEST_CASE("What a body changes through a borrow that its argument holds is known to callers") {
    const std::string held{"const W = struct<'r> { to: &'r mut Ints, n: i32 = 0, "
                           "pub const put = fn(&self): void { self.to.push(1); }; "
                           "pub const count = fn(&self): i32 { return self.n; }; }; "
                           "const add = fn(w: &W): void { w.to.push(1); }; "
                           "const see = fn(w: &W): i32 { return w.to.items[0] + w.n; }; "};
    const auto        used{[](std::string_view call) {
        return fmt::format("let mut l: Ints = .new(); let s = l.items; "
                           "let mut w: W = .{{ .to = &mut l }}; _ = &mut w; {} _ = sum(s);",
                           call);
    }};
    outlived(used("add(&w);"), held);
    outlived(used("w.put();"), held);
    accepted(used("_ = see(&w);"), held);
    accepted(used("_ = w.count();"), held);
    // By value, through another function, from a holder of the holder, and one nothing names
    outlived(used("take(w);"), held + "const take = fn(w: W): void { w.to.push(1); };");
    outlived(used("far(&w);"), held + "const far = fn(w: &W): void { add(w); };");
    outlived(used("let o: O = .{ .w = w }; deep(&o);"),
             held + "const O = struct<'r> { w: W<'r> }; const deep = fn(o: &O): void { "
                    "add(&o.w); };");
    outlived(used("let o: O = .{ .w = &w }; deep(&o);"),
             held + "const O = struct<'r> { w: &'r W<'r> }; const deep = fn(o: &O): void { "
                    "o.w.put(); };");
    // One that a parameter holds, passed on
    outlived(
        "",
        held + "pub const relay = fn(w: &W): i32 { let s = w.to.items; add(w); return sum(s); };");
    outlived(
        "",
        held + "pub const relay = fn(w: &W): i32 { let s = w.to.items; w.put(); return sum(s); };");
    accepted("",
             held + "pub const relay = fn(w: &W): i32 { let s = w.to.items; _ = see(w); return "
                    "sum(s); };");
    // Only the borrow that is written through counts
    const std::string two{"const Two = struct<'a, 'b> { x: &'a mut Ints, y: &'b mut Ints }; const "
                          "grow = fn(t: &Two): void { t.y.push(1); }; "};
    const auto        pair{[](std::string_view which) {
        return fmt::format("let mut l: Ints = .new(); let mut k: Ints = .new(); let s = {}.items; "
                           "let t: Two = .{{ .x = &mut l, .y = &mut k }}; grow(&t); _ = sum(s);",
                           which);
    }};
    accepted(pair("l"), two);
    outlived(pair("k"), two);
    // So it is for what a closure captured
    const auto captured{[](std::string_view which) {
        return fmt::format(
            "let mut l: Ints = .new(); let mut k: Ints = .new(); let s = {}.items; "
            "let t: Two = .{{ .x = &mut l, .y = &mut k }}; let go = fn(): void |t| {{ "
            "t.y.push(1); }}; go(); _ = sum(s);",
            which);
    }};
    accepted(captured("l"), two);
    outlived(captured("k"), two);
    // And for one inside a value whose type the parameter gives
    outlived(used("maybe(.some(&w));"),
             held + "const maybe = fn(w: builtin.Option(&W)): void { if (w) |x| { x.to.push(1); } "
                    "};");
}

TEST_CASE("A call whose body can't be read may change whatever its arguments hold") {
    const std::string held{"const W = struct<'r> { to: &'r mut Ints, n: i32 = 0 }; "};
    const auto        used{[](std::string_view call) {
        return fmt::format("let mut l: Ints = .new(); let s = l.items; "
                           "let w: W = .{{ .to = &mut l }}; {} _ = sum(s);",
                           call);
    }};
    outlived(used("go(see, &w);"),
             held + "const see = fn(w: &W): void { _ = w; }; const go = fn(g: fn(w: &W): void, w: "
                    "&W): void { g(w); };");
    const std::string sees{held + "const Sees = interface { pub const see = fn(&self, w: &W): "
                                  "void; }; const E = struct { n: i32 }; impl Sees for E { pub "
                                  "const see = fn(&self, w: &W): void { _ = self; _ = w; }; } "};
    outlived(used("let e: E = .{ .n = 1 }; let d: &dyn Sees = &e; d.see(&w);"), sees);
    accepted(used("let e: E = .{ .n = 1 }; e.see(&w);"), sees);
    outlived(used("let e: E = .{ .n = 1 }; go(&e, &w);"),
             sees + "const go = fn(e: &dyn Sees, w: &W): void { e.see(w); };");
    // Where it calls itself, what it does isn't known yet
    outlived("",
             held + "const walk = fn(w: &W, l: &Ints, n: i32): i32 { let s = w.to.items; "
                    "_ = l; if (n > 0) { _ = walk(w, l, n - 1); } return sum(s); }; "
                    "pub const go = fn(w: &W, l: &Ints): i32 { return walk(w, l, 1); };");
}

TEST_CASE("Dropping a value changes what its drop writes to through what it holds") {
    const auto             declared{[](std::string_view does) {
        return fmt::format(
            "const D = struct<'r> {{ to: &'r mut Ints }}; impl builtin.Drop for D {{ "
            "pub const drop = fn(&mut self): void {{ {} }}; }} const In = struct<'r> "
            "{{ n: i32, d: D<'r> }}; const Out = struct<'r> {{ in: In<'r> }};",
            does);
    }};
    const auto             push{declared("self.to.push(1);")};
    const std::string_view direct{
        "let mut l: Ints = .new(); let s = l.items; { let d: D = .{ .to = "
        "&mut l }; _ = &d; } _ = sum(s);"};
    outlived(direct, push);
    outlived(
        "let mut l: Ints = .new(); let s = l.items; { let o: Out = .{ .in = .{ .n = 1, .d = .{ "
        ".to = &mut l } } }; _ = &o; } _ = sum(s);",
        push);
    accepted(direct, declared("_ = self.to.items;"));
}

TEST_CASE("A closure that is only handed on still changes what it captured") {
    const std::string declared{
        "const W = struct<'r> { to: &'r mut Ints }; const add = fn(w: &W): void { w.to.push(1); }; "
        "const see = fn(w: &W): i32 { return w.to.items[0]; }; const run = fn(todo: impl Fn(): "
        "void): "
        "void { todo(); }; "};
    const auto used{[](std::string_view call) {
        return fmt::format("let mut l: Ints = .new(); let s = l.items; let w: W = .{{ .to = &mut l "
                           "}}; {} _ = sum(s);",
                           call);
    }};
    outlived(used("run(fn(): void |&w| { add(&w); });"), declared);
    outlived(used("run(fn(): void |&w| { run(fn(): void |&w| { add(&w); }); });"), declared);
    outlived(used("let g = fn(): void |&w| { w.to.push(1); }; run(g);"), declared);
    accepted(used("run(fn(): void |&w| { _ = see(&w); });"), declared);
    // Taking a value out of a captured variable is no borrow of the variable
    accepted("",
             "const C = struct<'r> { v: builtin.Option([]'r u8), pub const set = fn(&mut self, x: "
             "[]'r u8): void { let mut given: builtin.Option([]'r u8) = .some(x); let put = fn(): "
             "void |self, &mut given| { self.v = builtin.mem_replace(&mut given, .none); }; put(); "
             "}; };");
}

TEST_CASE("Each value of a pack, and one a default gives, is changed by itself") {
    const std::string      held{"const W = struct<'r> { to: &'r mut Ints }; "};
    const auto             used{[](std::string_view call, std::string_view which) {
        return fmt::format("let mut l: Ints = .new(); let mut k: Ints = .new(); let s = {}.items; "
                           "let a: W = .{{ .to = &mut l }}; let b: W = .{{ .to = &mut k }}; {} _ = "
                           "sum(s);",
                           which,
                           call);
    }};
    const std::string_view body{
        GENERATE("xs[1].to.push(n);", "let x = xs[1]; x.to.push(n);", "one(xs[1]);")};
    INFO(body);
    const auto second{fmt::format("{}const one = fn(w: &W): void {{ w.to.push(1); }}; const each = "
                                  "fn(n: i32, xs: auto...): void {{ _ = n; {} }};",
                                  held,
                                  body)};
    outlived(used("each(1, &a, &b);", "k"), second);
    accepted(used("each(1, &a, &b);", "l"), second);
    const auto every{held + "const each = fn(xs: auto...): void { unroll for (xs) |x| { "
                            "x.to.push(1); } };"};
    outlived(used("each(&a, &b);", "l"), every);
    outlived(used("each(&a, &b);", "k"), every);
    const auto filled{held + "const both = fn(w: &W, v: &W = w): void { v.to.push(1); };"};
    outlived(used("both(&a);", "l"), filled);
    accepted(used("both(&a);", "k"), filled);
}

TEST_CASE("Changing one of two values keeps nothing of either in the other") {
    const std::string held{"const W = struct<'r> { to: &'r mut Ints, n: []'r i32 }; "};
    accepted("",
             held + "pub const go = fn(c: bool, a: &W, b: &W): void { let x = if (c) a else b; "
                    "x.to.push(1); };");
    CHECK(raised(held + "pub const go = fn(c: bool, a: &mut W, b: &mut W, z: []i32): void { let x "
                        "= if (c) a else b; x.n = z; };",
                 "")
              .front() == error::UNDECLARED_OUTLIVES);
}

TEST_CASE("A future changes what it was given once it runs, not when it is made") {
    const std::string declared{
        "const W = struct<'r> { to: &'r mut Ints }; const add = async fn(w: &W): void { "
        "w.to.push(1); }; "};
    const auto used{[](std::string_view then) {
        return fmt::format("pub const go = async fn(): i32 {{ let mut l: Ints = .new(); let s = "
                           "l.items; let w: W = .{{ .to = &mut l }}; let later = add(&w); {} }};",
                           then);
    }};
    accepted("", declared + used("let n = sum(s); later.await; return n;"));
    outlived("", declared + used("later.await; return sum(s);"));
}

TEST_CASE("The mark on what holds a borrow promises the change, whatever the body does") {
    const std::string      held{"const W = struct<'r> { to: &'r mut Ints, n: i32 = 0 }; "};
    const std::string_view body{"let mut l: Ints = .new(); let s = l.items; "
                                "let w: W = .{ .to = &mut l }; see(&w); _ = sum(s);"};
    accepted(body, held + "const see = fn(w: &W): void { _ = w; };");
    outlived(body, held + "const see = fn(@[invalidates] w: &W): void { _ = w; };");
    CHECK(raised(held + "pub const see = fn(@[invalidates] w: &Ints): void { _ = w; };", "") ==
          std::vector{error::ILLEGAL_ATTRIBUTE});
}

TEST_CASE("A function's own `&mut` that it changes by way of a holder has to be marked") {
    const std::string held{"const W = struct<'r> { to: &'r mut Ints }; const add = fn(w: &W): "
                           "void { w.to.push(1); }; "};
    CHECK(raised(held +
                     "pub const go = fn(l: &mut Ints): void { let w: W = .{ .to = l }; add(&w); };",
                 "") == std::vector{error::UNMARKED_INVALIDATES});
    accepted("",
             held +
                 "pub const go = fn(@[invalidates] l: &mut Ints): void { let w: W = .{ .to = l }; "
                 "add(&w); };");
}

TEST_CASE("The error says where the function changes what it was given") {
    const auto found{analyzed(fmt::format(
        "{}const W = struct<'r> {{ to: &'r mut Ints }};\nconst add = fn(w: &W): void {{ "
        "w.to.push(1); }};\npub const f = fn(): i32 {{ let mut l: Ints = .new(); let s = l.items; "
        "let w: W = .{{ .to = &mut l }}; add(&w); return sum(s); }};",
        PRELUDE))};
    REQUIRE(found.errors.size() == 1);
    CHECK(std::ranges::any_of(found.errors[0].get_notes(), [](const auto& note) {
        return note.text == "`add` changes it here";
    }));
}

TEST_CASE("A borrow made again in a later turn leaves the earlier one ended") {
    outlived("let mut l: Ints = .new(); let mut s: []i32 = &.{ 1 }; for (0..3) |_| { "
             "let fresh = l.items; _ = sum(s); s = fresh; l.push(1); }");
    accepted("let mut l: Ints = .new(); for (0..3) |_| { let fresh = l.items; _ = sum(fresh); "
             "l.push(1); }");
}

TEST_CASE("A call that leaves defaults off ends as much as one that gives them") {
    const std::string_view declared{
        "const grow = fn(@[invalidates] x: &mut Ints, n: i32 = 1): void "
        "{ x.push(n); };"};
    outlived("let mut l: Ints = .new(); let s = l.items; grow(&mut l); _ = sum(s);", declared);
    outlived("let mut l: Ints = .new(); let s = l.items; grow(&mut l, 2); _ = sum(s);", declared);
}

TEST_CASE("What a global holds goes when a call may change it, however far away") {
    const std::string declared{
        "let mut every: Ints = .new(); const grow = fn(): void { every.push(1); "
        "}; const through = fn(): void { grow(); }; const see = fn(): i32 { "
        "return sum(every.items); }; "};
    outlived("let s = every.items; grow(); _ = sum(s);", declared);
    outlived("let s = every.items; through(); _ = sum(s);", declared);
    accepted("let s = every.items; _ = see(); _ = sum(s);", declared);
    CHECK(raised(declared + "pub const lasting = fn(): []'static i32 { return every.items; };",
                 "") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("Reading a temporary's memory ends with the function, or as a later turn makes another") {
    outlived("", "pub const g = fn(n: i32): []i32 { return &.{ n, n + 1 }; };");
    outlived("", "pub const g = fn(n: i32): &i32 { return &(n + 1); };");
    accepted("", "pub const g = fn(): []i32 { return &.{ 1, 2 }; };");
    accepted("", "pub const g = fn(n: i32): i32 { let s: []i32 = &.{ n, n + 1 }; return s[0]; };");
    outlived("let mut fs: [3]dyn Fn(): i32 = undefined; for (0..3) |i| { let n = @intCast(i32, i); "
             "fs[i] = fn(): i32 { return n; }; } _ = fs[0]();");
}

TEST_CASE("An impl for many types ends what the one it is made for does, with no mark") {
    constexpr std::string_view WRAPS{R"(
const Step = interface { pub const step = fn(&mut self): i32; };
const Grows = struct {
    all: Ints, n: i32,
    pub const at = fn(&self): &i32 { return &self.all.items[0]; };
};
impl Step for Grows { @[invalidates] pub const step = fn(&mut self): i32 { self.all.push(1); return 1; }; }
const Counts = struct { all: Ints, n: i32, pub const at = fn(&self): &i32 { return &self.all.items[0]; }; };
impl Step for Counts { pub const step = fn(&mut self): i32 { self.n += 1; return self.n; }; }
const Wrap = fn(comptime I: type): type { return struct { inner: I }; };
impl(I: type) Step for Wrap(I) where I: Step {
    pub const step = fn(&mut self): i32 { return self.inner.step(); };
}
)"};
    constexpr std::string_view HELD{
        "let mut w: Wrap({}) = .{{ .inner = .{{ .all = .new(), .n = 0 }} }}; "
        "let p = w.inner.at(); _ = w.step(); _ = *p;"};
    CHECK(raised(WRAPS, fmt::format(fmt::runtime(HELD), "Counts")).empty());
    CHECK(raised(WRAPS, fmt::format(fmt::runtime(HELD), "Grows")) ==
          std::vector{error::BORROW_OUTLIVED});
    // So does one of those around another
    constexpr std::string_view TWICE{
        "let mut w: Wrap(Wrap(Grows)) = .{ .inner = .{ .inner = .{ .all = .new(), .n = 0 } } }; "
        "let p = w.inner.inner.at(); _ = w.step(); _ = *p;"};
    CHECK(raised(WRAPS, TWICE) == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("Writing through a borrow of a payload leaves the borrow good") {
    constexpr std::string_view HOLDS{"const S = struct { now: builtin.Option(i32) };"};
    CHECK(raised(HOLDS,
                 "let mut s: S = .{ .now = .some(1) }; "
                 "if (s.now) |&mut x| { x += 1; _ = *x; }")
              .empty());
    CHECK(raised(HOLDS,
                 "let mut s: S = .{ .now = .some(1) }; "
                 "if (s.now) |&mut x| { s.now = .none; _ = *x; }") ==
          std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("What a function in a field gives borrows nothing its type can't hold") {
    constexpr std::string_view CALLS{R"(
const Calls = fn<'r>(comptime F: type): type { return struct {
    from: &'r i32, f: F,
    pub const go = fn(&mut self): builtin.Option([]i32) { return .some((self.f)(1)); };
}; };
const pair = fn(n: i32): []i32 { const xs = [_]i32{ 1, 2 }; _ = n; return xs[..]; };
)"};
    CHECK(raised(CALLS,
                 "let n: i32 = 1; let mut c: Calls(@TypeOf(pair)) = .{ .from = &n, .f = pair }; "
                 "_ = c.go();")
              .empty());
}

TEST_CASE("An impl for many types still says what it moves of a parameter that isn't its own") {
    constexpr std::string_view FILLS{R"(
const Fill = interface { pub const fill = fn(&self, into: &mut Ints): void; };
const Wrap = fn(comptime T: type): type { return struct { v: T }; };
impl(T: type) Fill for Wrap(T) {
    pub const fill = fn(&self, into: &mut Ints): void { into.push(1); };
}
)"};
    CHECK(raised(FILLS,
                 "let mut l: Ints = .new(); let w: Wrap(i32) = .{ .v = 1 }; w.fill(&mut l);") ==
          std::vector{error::UNMARKED_INVALIDATES});
}

TEST_CASE("A method that calls itself may change what its receiver holds") {
    constexpr std::string_view RECURSES{R"(
const Go = interface { pub const go = fn(&mut self): i32; };
const Wrap = fn(comptime T: type): type { return struct { all: Ints, n: T }; };
impl(T: type) Go for Wrap(T) {
    pub const go = fn(&mut self): i32 {
        let held = self.all.items;
        if (self.n > 0) { self.n -= 1; _ = self.go(); return sum(held); }
        self.all.push(1);
        return 0;
    };
}
)"};
    outlived("let mut w: Wrap(i32) = .{ .all = .new(), .n = 1 }; _ = w.go();", RECURSES);
}

TEST_CASE(
    "A payload is gone once the one around it is written over, though not once it is itself") {
    constexpr std::string_view NESTED{
        "const O = builtin.Option; const S = struct { now: O(O(i32)) };"};
    outlived("let mut s: S = .{ .now = .some(.some(1)) }; if (s.now) |&mut outer| { "
             "if (outer) |&mut inner| { outer = .none; _ = inner + 1; } }",
             NESTED);
    accepted("let mut s: S = .{ .now = .some(.some(1)) }; if (s.now) |&mut outer| { "
             "if (outer) |&mut inner| { inner = 5; _ = inner + 1; } }",
             NESTED);
}

TEST_CASE("What a method reaches by a borrow of a borrow is still what it was given") {
    const auto reach{GENERATE("self.all.push(1);",
                              "let h = &mut self.all; h.push(1);",
                              "let s = &mut self.in; s.all.push(1);",
                              "let s = &mut self.in; let h = &mut s.all; h.push(1);")};
    CAPTURE(reach);
    CHECK(raised(fmt::format(
                     "const In = struct {{ all: Ints }}; const S = struct {{ all: Ints, in: In, "
                     "pub const go = fn(&mut self): void {{ {} }}; }};",
                     reach),
                 "let mut s: S = .{ .all = .new(), .in = .{ .all = .new() } }; s.go();") ==
          std::vector{error::UNMARKED_INVALIDATES});
}

TEST_CASE("A closure called through what holds it ends what was borrowed from its captures") {
    constexpr std::string_view LIST{R"(
        const List = struct {
            items: ^mut i32,
            @[invalidates] pub const clear = fn(&mut self): void { self.items = ^mut STORE; };
            pub const at = fn(&self): &i32 { return @refFromPtr(self.items); };
        };
        let mut STORE: i32 = 5;
        const Holds = fn(comptime F: type): type { return struct { f: F }; };
        const Lent = fn(comptime F: type): type { return struct<'r> { f: &'r F }; };
        const through = fn(h: &auto): void { h.f(); };
        pub const main = fn(): i32 {
            let mut l: List = .{ .items = ^mut STORE };
            let clear = fn(): void |&mut l| { l.clear(); };
    )"};
    const auto call{GENERATE(as<std::string_view>{},
                             "let g = &clear; g();",
                             "let h: Holds(@TypeOf(clear)) = .{ .f = clear }; h.f();",
                             "let h: Holds(@TypeOf(clear)) = .{ .f = clear }; let k = &h; k.f();",
                             "let h: Lent(@TypeOf(clear)) = .{ .f = &clear }; h.f();",
                             "let h: Holds(@TypeOf(clear)) = .{ .f = clear }; through(&h);")};
    CAPTURE(call);
    CHECK(helpers::raised(fmt::format("{}let first = l.at(); {} return *first; }};", LIST, call),
                          error::BORROW_OUTLIVED));
    CHECK(helpers::analyze_accepted(
              fmt::format("{}{} let first = l.at(); return *first; }};", LIST, call))
              .warnings()
              .empty());
}

} // namespace ghoti::tests
