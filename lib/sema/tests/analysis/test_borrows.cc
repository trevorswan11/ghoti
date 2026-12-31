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

namespace ghoti::tests {

namespace {

constexpr std::string_view PRELUDE{R"(
const Option = builtin.Option;
const Holder = struct<'r> { p: &'r i32, n: i32 = 0 };
const Buffer = struct { items: [4]i32 = .{ 1, 2, 3, 4 }, pub const all = fn(&self): []i32 { return self.items[0..4]; }; };
const List = struct<'r> {
    last: Option(&'r i32) = .none,
    pub const push = fn(&mut self, p: &'r i32): void { self.last = .some(p); };
    pub const get = fn(&self): Option(&'r i32) { return self.last; };
};
const Unit = union<'r>(enum) { num: usize, text: []'r u8 };
const id = fn(p: &i32): &i32 { return p; };
const pick = fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = y; return x; };
const read = fn(p: &i32): void { _ = p; };
const text = fn(s: []u8): void { _ = s; };
)"};

[[nodiscard]] auto analyzed(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{PRELUDE} + std::string{source});
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {.testing = true}, {});
}

// The text each warning points at, and the first note's
[[nodiscard]] auto raised(std::string_view source) -> std::vector<std::string> {
    INFO(source);
    const auto               found{analyzed(source)};
    std::vector<std::string> messages;
    for (const auto& reported : found.errors) {
        CHECK(reported.get_error() == sema::error::BORROW_OUTLIVED);
        CHECK(reported.get_notes().size() == 2);
        messages.emplace_back(*reported.get_message());
    }
    return messages;
}

[[nodiscard]] auto body(std::string_view statements) -> std::string {
    return "pub const run = fn(on: bool): void {\n    _ = on;\n" + std::string{statements} +
           "\n};\n";
}

auto check_one(const std::string& source, std::string_view says) -> void {
    const auto messages{raised(source)};
    INFO(source);
    REQUIRE(messages.size() == 1);
    INFO(messages[0]);
    CHECK(messages[0].contains(says));
}

auto check_none(const std::string& source) -> void {
    const auto messages{raised(source)};
    INFO(source);
    for (const auto& message : messages) { UNSCOPED_INFO(message); }
    CHECK(messages.empty());
}

} // namespace

TEST_CASE("A returned borrow of a local is refused, however it got there") {
    const std::string_view functions[]{
        "pub const f = fn(): &i32 { let x: i32 = 7; let p = &x; return p; };",
        "pub const f = fn(): Holder { let x: i32 = 7; return .{ .p = &x }; };",
        "pub const f = fn(): &i32 { let x: i32 = 7; return id(&x); };",
        "pub const f = fn(): []i32 { let x: [3]i32 = .{ 1, 2, 3 }; return x[0..2]; };",
        "pub const f = fn(y: &i32): &i32 { let x: i32 = 7; return pick(&x, y); };",
        "pub const f = fn(): []i32 { let b: Buffer = .{}; return b.all(); };",
        "pub const f = fn(on: bool, y: &i32): &i32 { let x: i32 = 7; return if (on) &x else y; };",
        "pub const f = fn(): Option(&i32) { let x: i32 = 7; return .some(&x); };",
        "pub const f = fn(): &i32 { let x: i32 = 7; let h: Holder = .{ .p = &x }; return h.p; };",
    };
    for (const auto source : functions) {
        check_one(std::string{source}, "which ends with the function");
    }
}

TEST_CASE("Returning a borrow of an argument, a static or a value is fine") {
    const std::string_view functions[]{
        "pub const f = fn(y: &i32): &i32 { let x: i32 = 7; return pick(y, &x); };",
        "pub const f = fn(y: &i32): &i32 { let p = y; return id(p); };",
        "pub const f = fn(): []u8 { return \"abc\"; };",
        "pub const f = fn(): i32 { let x: i32 = 7; let p = &x; return *p; };",
        "pub const f = fn(b: &Buffer): []i32 { return b.all(); };",
        "pub const f = fn(b: &Buffer): []i32 { let c = b; return c.items[1..2]; };",
        "pub const f = fn(l: List): Option(&i32) { return l.get(); };",
        "pub const f = fn(h: Holder): &i32 { let g = h; return g.p; };",
        "pub const f = fn(): ^i32 { let x: i32 = 7; let p = ^x; return p; };",
    };
    for (const auto source : functions) { check_none(std::string{source}); }
}

TEST_CASE("A borrow used after its block is refused") {
    constexpr std::string_view AFTER{"after the block that declares it"};
    check_one(body(R"(
    let mut s: []i32 = undefined;
    { let x: [3]i32 = .{ 1, 2, 3 }; s = x[0..3]; }
    _ = s[1];)"),
              AFTER);
    check_one(body(R"(
    let y: i32 = 1;
    let mut h: Holder = .{ .p = &y };
    if (on) { let x: i32 = 2; h = .{ .p = &x }; }
    read(h.p);)"),
              AFTER);
    check_one(body(R"(
    let mut list: List = .{};
    { let x: i32 = 2; list.push(&x); }
    _ = list.get();)"),
              AFTER);
    check_one(body(R"(
    let y: i32 = 1;
    let mut h: Holder = .{ .p = &y };
    let mut i: i32 = 0;
    while (i < 3) : (i += 1) { read(h.p); let x: i32 = i; h = .{ .p = &x }; })"),
              AFTER);
    check_one(body(R"(
    let y: i32 = 1;
    let mut h: Holder = .{ .p = &y };
    while (on) { let x: i32 = 2; h = .{ .p = &x }; break; }
    read(h.p);)"),
              AFTER);
    check_one(body(R"(
    let kept = if (on) blk: { let x: [2]i32 = .{ 1, 2 }; break :blk x[..]; } else &.{ 1, 2 };
    _ = kept[0];)"),
              AFTER);
    check_one(body(R"(
    let mut o: Option(&i32) = .none;
    { let x: i32 = 2; o = .some(&x); }
    if (o) |v| read(v);)"),
              AFTER);
}

TEST_CASE("A stale borrow nothing uses, or that was replaced, is fine") {
    check_none(body(R"(
    let y: i32 = 1;
    let mut h: Holder = .{ .p = &y };
    { let x: i32 = 2; h = .{ .p = &x }; read(h.p); }
    h = .{ .p = &y };
    read(h.p);)"));
    check_none(body(R"(
    let mut s: []i32 = &.{ 1, 2 };
    { let x: [2]i32 = .{ 1, 2 }; s = x[..]; _ = s[0]; })"));
    check_none(body(R"(
    let mut i: i32 = 0;
    while (i < 3) : (i += 1) { let x: i32 = i; let p = &x; read(p); })"));
    // Each turn's `x` is another, which a path that never lent it knows nothing of
    check_none(body(R"(
    let mut i: i32 = 0;
    while (i < 3) : (i += 1) {
        let x: [2]i32 = .{ 1, i };
        let mut s: Option([]i32) = .none;
        if (on) s = .some(x[..]);
        if (s) |v| { _ = v[0]; }
    })"));
    // A write through a reference copies the value, and borrows nothing
    check_none(body(R"(
    let mut y: i32 = 1;
    let mut p = &mut y;
    { let x: i32 = 2; p = x; }
    read(p);)"));
}

TEST_CASE("A method called through a raw pointer borrows nothing") {
    check_none("pub const f = fn(b: ^Buffer): []i32 { let p = b; return p.all(); };");
}

TEST_CASE("What a function only declared gives back may borrow from any argument") {
    constexpr std::string_view DECLARED{"extern const first: fn(p: &i32): &i32;\n"};
    check_one(std::string{DECLARED} +
                  "pub const f = fn(): &i32 { let x: i32 = 7; return first(&x); };",
              "which ends with the function");
    check_none(std::string{DECLARED} + "pub const f = fn(p: &i32): &i32 { return first(p); };");
}

TEST_CASE("Only the field that borrows from what ended is stale") {
    constexpr std::string_view PAIR{"const Two = struct<'a, 'b> { a: &'a i32, b: &'b i32 };\n"};
    const auto                 two{[&](std::string_view field) {
        return std::string{PAIR} + body(std::string{R"(
    let y: i32 = 1;
    let mut t: Two = .{ .a = &y, .b = &y };
    { let x: i32 = 2; t = .{ .a = &y, .b = &x }; }
    read(t.)"} + std::string{field} + ");");
    }};
    check_none(two("a"));
    check_one(two("b"), "after the block that declares it");
}

TEST_CASE("Several borrows of one value are fine, and so is lending to one declared first") {
    check_none(body(R"(
    let mut x: i32 = 1;
    let a = &mut x;
    let b = &mut x;
    a = 2;
    b = 3;
    a = x;)"));
    check_none(body(R"(
    let mut list: List = .{};
    let x: i32 = 2;
    list.push(&x);
    _ = list.get();)"));
}

TEST_CASE("Changing a union ends borrows of what it held") {
    constexpr std::string_view REPLACED{"after it was given another value"};
    check_one(body(R"(
    let mut u: Unit = .{ .text = "abc" };
    match (u) {
        .text(|&mut t|) => { u = .{ .num = 7 }; text(t); },
        .num => {},
    })"),
              REPLACED);
    check_one(body(R"(
    let mut o: Option(i32) = .some(1);
    if (o) |&mut v| { o = .none; read(v); })"),
              REPLACED);
    check_one(body(R"(
    let mut o: Option(i32) = .some(1);
    while (o) |&mut v| { o = .none; read(v); })"),
              REPLACED);
    check_one(body(R"(
    let mut o: Option(i32) = .some(1);
    let whole = &mut o;
    if (o) |&mut v| { whole = .none; read(v); })"),
              REPLACED);
}

TEST_CASE("Writing inside a payload, or to a union read by value, is fine") {
    check_none(body(R"(
    let mut o: Option(i32) = .some(1);
    if (o) |&mut v| { v = 2; read(v); })"));
    check_none(body(R"(
    let mut o: Option(i32) = .some(1);
    while (o) |v| { o = .none; read(&v); })"));
    check_none(body(R"(
    let mut u: Unit = .{ .text = "abc" };
    match (u) { .text(|t|) => { u = .{ .num = 7 }; text(t); }, .num => {}, })"));
}

TEST_CASE(
    "A borrow of a moved value is refused, and one of a value moved out of a borrow doesn't") {
    check_one(body(R"(
    let h: i32 = 1;
    let p = &h;
    let g = move h;
    read(&g);
    read(p);)"),
              "was moved");
    // A method that takes a move-only value uses it up
    check_one("@[move_only] const Held = struct { n: i32, "
              "const at = fn(&self): &i32 { return &self.n; }; "
              "const done = fn(self): void { _ = self; }; };\n" +
                  body(R"(
    let h: Held = .{ .n = 1 };
    let p = h.at();
    h.done();
    read(p);)"),
              "was moved");
}

TEST_CASE("A closure carries what it borrows") {
    check_one("const one = fn(): i32 { return 1; };\n" + body(R"(
    let mut k: dyn Fn(): i32 = one;
    { let mut x: i32 = 2; x += 1; k = fn(): i32 |&x| { return x; }; }
    _ = k();)"),
              "after the block that declares it");
}

TEST_CASE("A call's result keeps what a pack, or a region beside other arguments, was given") {
    constexpr std::string_view source{R"(
const only = fn(xs: auto...): &i32 { return xs[0]; };
const Row = fn(comptime T: type, comptime n: usize): type {
    return struct { v: T, pub const size = n; };
};
const held = fn<'a>(r: Row(&'a i32, 4)): &'a i32 { return r.v; };
)"};
    for (const std::string_view call : {"only(&x)", "held(.{ .v = &x })"}) {
        const auto after{
            fmt::format("let y: i32 = 1;\n    let mut h: Holder = .{{ .p = &y }};\n"
                        "    {{ let x: i32 = 2; h = .{{ .p = {} }}; }}\n    read(h.p);",
                        call)};
        check_one(std::string{source} + body(after), "after the block that declares it");
    }
}

TEST_CASE("Nothing turns the check off") {
    CHECK(raised("pub const f = fn(): &i32 { let x: i32 = 7; let p = &x;\n return p; // "
                 "NOLINT(regions)\n};")
              .size() == 1);
}

TEST_CASE("What a copy writes through a slice of a slice is in the first one too") {
    const auto copy{GENERATE(as<std::string_view>{},
                             "@memcpy(to[..], from[..]);",
                             "@memcpy(to[..], &from);",
                             "@memmove(to[..], from[..]);",
                             "@memmove(to[..], &from);")};
    CAPTURE(copy);
    check_one(body(fmt::format("let mut held = [_][]i32{{ &.{{}} }}; let to = held[..]; "
                               "{{ let n = [_]i32{{ 7 }}; let from = [_][]i32{{ n[..] }}; {} }} "
                               "_ = to[0][0];",
                               copy)),
              "This uses a borrow of `n` after the block that declares it");
    check_none(body(fmt::format("let mut held = [_][]i32{{ &.{{}} }}; let to = held[..]; "
                                "let n = [_]i32{{ 7 }}; {{ let from = [_][]i32{{ n[..] }}; {} }} "
                                "_ = to[0][0];",
                                copy)));
}

TEST_CASE("A generic that calls itself with a longer type each time is stopped early") {
    const auto grow{GENERATE(as<std::string_view>{},
                             "step(&mut g);",
                             "let mut h = .{ g }; step(&mut h);",
                             "let mut h = [_]@TypeOf(g){ g }; step(&mut h);")};
    CAPTURE(grow);
    CHECK(helpers::raised(fmt::format("const step = fn(g: &mut auto): void {{ {} }};\n"
                                      "pub const main = fn(): i32 {{ let mut g = 1i32; "
                                      "step(&mut g); return g; }};\n",
                                      grow),
                          sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED));
}

} // namespace ghoti::tests
