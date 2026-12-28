#include <algorithm>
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
#include "sema/warnings.hh"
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
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.regions_policy = sema::warning_level::WARN}, {});
}

[[nodiscard]] auto warned(std::string_view declared, std::string_view body) -> std::vector<error> {
    const auto source{fmt::format(
        "{}{}\npub const f = fn(on: bool): void {{ _ = on; {} }};\n", PRELUDE, declared, body)};
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    std::vector<error> out;
    for (const auto& d : found.warnings) {
        const auto code{d.get_error()};
        if (code == error::BORROW_OUTLIVED || code == error::UNMARKED_INVALIDATES ||
            code == error::UNDECLARED_OUTLIVES) {
            out.emplace_back(code);
        }
    }
    return out;
}

auto outlived(std::string_view body, std::string_view declared = "") -> void {
    CAPTURE(body, declared);
    CHECK(warned(declared, body) == std::vector{error::BORROW_OUTLIVED});
}

auto accepted(std::string_view body, std::string_view declared = "") -> void {
    CAPTURE(body, declared);
    CHECK(warned(declared, body).empty());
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
    CHECK(warned("const more = async fn(@[invalidates] l: &mut Ints): void { l.push(1); }; "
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
        CHECK(warned(declared, "") == std::vector{error::UNMARKED_INVALIDATES});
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
    const auto at{std::ranges::find_if(found.warnings, [](const auto& d) {
        return d.get_error() == error::UNMARKED_INVALIDATES;
    })};
    REQUIRE(at != found.warnings.end());
    REQUIRE(at->get_fixes().size() == 1);
    const auto fixed{helpers::edited(source, at->get_fixes()[0].edits)};
    CAPTURE(fixed);
    const auto after{analyzed(fixed)};
    helpers::check_errors<sema::diagnostic>(after.errors);
    CHECK(std::ranges::none_of(after.warnings, [](const auto& d) {
        return d.get_error() == error::UNMARKED_INVALIDATES;
    }));
}

TEST_CASE("An impl may not end more borrows than its interface says") {
    constexpr std::string_view IMPL{
        "impl Grows for Ints { pub const grow = @[invalidates] fn(&mut self): void { "
        "self.push(1); }; }"};
    CHECK(warned(fmt::format("const Grows = interface {{ pub const grow = fn(&mut self): void; }}; "
                             "{}",
                             IMPL),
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

TEST_CASE("The mark goes on what is taken by `&mut`") {
    const std::string_view source{
        GENERATE("pub const f = fn(@[invalidates] x: i32): void { _ = x; };",
                 "pub const f = fn(@[invalidates] x: &i32): void { _ = x; };",
                 "pub const S = struct { @[invalidates] pub const f = fn(&self): void { _ = self; "
                 "}; };",
                 "pub const S = struct { @[invalidates] pub const f = fn(self): void { _ = self; "
                 "}; };")};
    CAPTURE(source);
    CHECK(helpers::raised(source, error::ILLEGAL_ATTRIBUTE));
}

} // namespace ghoti::tests
