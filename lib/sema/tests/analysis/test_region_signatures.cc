#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "sema/warnings.hh"

namespace ghoti::tests {

namespace {

using sema::error;

constexpr std::string_view PRELUDE{R"(const Option = builtin.Option;
const Result = builtin.Result;
const Words = struct<'r> {
    text: []'r u8,
    other: []'r u8 = "",

    pub const peek = fn(&self): []u8 { return self.text; };
    pub const own = fn(&self): []'r u8 { return self.text; };
    pub const swap = fn(&mut self): void { self.text = self.other; };
};
const Cell = fn(comptime T: type): type {
    return struct {
        value: T,
        at: ^mut T,

        pub const get = fn(&self): &T { return &self.value; };
        pub const put = fn(&mut self, v: T): T { let old = self.value; self.value = v; return old; };
        pub const some = fn(&mut self): Option(&mut T) { return .some(&mut self.value); };
        pub const raw = fn(&self): &T { return @refFromPtr(self.at); };
    };
};
const id = fn(x: &i32): &i32 { return x; };
)"};

[[nodiscard]] auto analyzed(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{PRELUDE} + std::string{source});
    return helpers::diagnostics_of(
        loader, helpers::TEST_FILENAME, {.regions_policy = sema::warning_level::WARN}, {});
}

// Each warning's code, in order
[[nodiscard]] auto warned(std::string_view source) -> std::vector<error> {
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    std::vector<error> codes;
    for (const auto& warning : found.warnings) { codes.emplace_back(warning.get_error()); }
    return codes;
}

// `source` with the first fix of its only warning applied
[[nodiscard]] auto fixed(std::string_view source) -> std::string {
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& fixes{found.warnings.begin()->get_fixes()};
    REQUIRE(fixes.size() == 1);
    const auto out{
        helpers::edited(std::string{PRELUDE} + std::string{source}, fixes.front().edits)};
    return out.substr(PRELUDE.size());
}

} // namespace

TEST_CASE("A body that returns or keeps more than its signature says warns, and the fix says it") {
    const auto [source, says]{GENERATE(table<std::string_view, std::string_view>({
        {"pub const f = fn<'a>(x: &'a i32, y: &i32): &'a i32 { _ = x; return y; };",
         "pub const f = fn<'a>(x: &'a i32, y: &'a i32): &'a i32 { _ = x; return y; };"},
        {"pub const f = fn<'a>(x: &'a i32, y: &i32, on: bool): &'a i32 { return if (on) x else y; "
         "};",
         "pub const f = fn<'a>(x: &'a i32, y: &'a i32, on: bool): &'a i32 { return if (on) x else "
         "y; };"},
        {"pub const f = fn(w: &mut Words, s: []u8): void { w.text = s; };",
         "pub const f = fn<'a>(w: &mut Words<'a>, s: []'a u8): void { w.text = s; };"},
        {"pub const f = fn(w: &mut Words, s: []u8): void { w = .{ .text = s }; };",
         "pub const f = fn<'a>(w: &mut Words<'a>, s: []'a u8): void { w = .{ .text = s }; };"},
        {"pub const f = fn<'a, 'b>(w: &mut Words<'a>, s: []'b u8): void { w.text = s; };",
         "pub const f = fn<'a, 'b: 'a>(w: &mut Words<'a>, s: []'b u8): void { w.text = s; };"},
        {"pub const f = fn<'a, 'b, 'c: 'b>(w: &mut Words<'a>, s: []'c u8, t: []'b u8): void { _ = "
         "t; w.text = s; };",
         "pub const f = fn<'a, 'b, 'c: 'b + 'a>(w: &mut Words<'a>, s: []'c u8, t: []'b u8): void { "
         "_ = t; w.text = s; };"},
        {"pub const f = fn(x: []u8): []'static u8 { return x; };",
         "pub const f = fn(x: []'static u8): []'static u8 { return x; };"},
        {"pub const S = struct { n: i32, pub const f = fn(&self, o: &i32): &i32 { _ = self; return "
         "o; }; };",
         "pub const S = struct { n: i32, pub const f = fn<'a>(&self, o: &'a i32): &'a i32 { _ = "
         "self; return o; }; };"},
        {"pub const S = struct<'a> { t: []'a u8, pub const f = fn(&mut self, o: []u8): void { "
         "self.t = o; }; };",
         "pub const S = struct<'a> { t: []'a u8, pub const f = fn(&mut self, o: []'a u8): void { "
         "self.t = o; }; };"},
        {"pub const S = struct<'a> { t: []'a u8, pub const f = fn(&self, o: [:0]u8): []u8 { _ = "
         "self; return o; }; };",
         "pub const S = struct<'a> { t: []'a u8, pub const f = fn<'b>(&self, o: [:0]'b u8): []'b "
         "u8 { _ = self; return o; }; };"},
        {"pub const f = fn<'a>(c: Cell([]'a u8), s: []u8): []'a u8 { let mut d = c; return "
         "d.put(s); };",
         "pub const f = fn<'a>(c: Cell([]'a u8), s: []'a u8): []'a u8 { let mut d = c; return "
         "d.put(s); };"},
    }))};
    CAPTURE(source);
    CHECK(warned(source) == std::vector{error::UNDECLARED_OUTLIVES});
    const auto after{fixed(source)};
    CHECK(after == says);
    CHECK(warned(after).empty());
}

TEST_CASE("A body may return and keep what its signature says, or less") {
    const std::string_view source{GENERATE(
        "pub const f = fn(x: &i32, y: &i32): &i32 { _ = x; return y; };",
        "pub const f = fn<'a, 'b: 'a>(w: &mut Words<'a>, s: []'b u8): void { w.text = s; };",
        "pub const f = fn<'a, 'b: 'a, 'c: 'b>(x: &'c i32, y: &'b i32, z: &'a i32): &'a i32 "
        "{ _ = y; _ = z; return x; };",
        "pub const f = fn(w: &mut Words): void { w.text = \"abc\"; };",
        "pub const f = fn(w: &mut Words): void { w.swap(); };",
        "pub const f = fn(w: Words): []u8 { return w.own(); };",
        // What a borrow reaches is there for at least as long as the borrow
        "pub const f = fn<'a, 'b>(x: &'a []'b u8): []'a u8 { return *x; };",
        "pub const f = fn<'a, 'b>(x: &'a []'b u8): []'b u8 { return *x; };",
        "pub const f = fn(a: []u8, n: usize): []u8 { return a[n..]; };",
        "pub const f = fn(a: [][]u8): []u8 { return a[0]; };",
        // What a type parameter's value holds comes with it
        "pub const f = fn<'a>(c: &mut Cell([]'a u8), s: []'a u8): []'a u8 { return c.put(s); };",
        "pub const f = fn(c: &mut Cell([]u8)): Option(&mut []u8) { return c.some(); };",
        "pub const f = fn(c: &Cell([]u8)): &[]u8 { return c.raw(); };",
        // A literal's parts are told apart once its type is known
        "pub const f = fn<'a, 'b>(a: []'a u8, b: []'b u8): Result(struct { []'a u8, []'b u8 }, "
        "i32) "
        "{ return .ok(.{ a, b }); };",
        "pub const f = fn<'a, 'b>(a: []'a u8, b: []'b u8, on: bool): "
        "Result(struct { []'a u8, []'b u8 }, i32) { errdefer {} "
        "return .ok(if (on) .{ a, b } else .{ a, \"\" }); };",
        "pub const f = fn(x: &i32): auto { return x; };",
        "pub const f = fn<'a, 'b>(a: []'a u8, b: []'b u8): [1]struct { []'a u8, []'b u8 } "
        "{ return .{ .{ a, b } }; };",
        "pub const f = fn<'a, 'b>(a: []'a u8, b: []'b u8): [1]struct { []'a u8, []'b u8 } "
        "{ return [1]struct { []u8, []u8 }{ .{ a, b } }; };",
        // A `mut` field is given out by a read-only `self`
        "pub const S = struct { mut n: i32, pub const f = fn(&self): &mut i32 { return &mut "
        "self.n; "
        "}; };",
        "pub const g = async fn(x: &i32): i32 { return *x; };\n"
        "pub const f = async fn(x: &i32): i32 { return g(x).await; };")};
    CAPTURE(source);
    CHECK(warned(source).empty());
}

TEST_CASE("A local's borrow kept where the caller sees it warns") {
    CHECK(warned(
              "pub const f = fn(w: &mut Words): void { let b: [2]u8 = .{ 1, 2 }; w.text = b[0..1]; "
              "};") == std::vector{error::BORROW_OUTLIVED});
    CHECK(warned("pub const f = fn(w: &mut Words): void { let b: [2]u8 = .{ 1, 2 }; let v = w; "
                 "v.text = b[0..1]; };") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A borrow of part of a parameter keeps what is written through it") {
    constexpr std::string_view held{
        "const Outer = struct<'r> { inner: Words<'r>, n: i32, "
        "pub const get = fn(&mut self): &mut Words<'r> { return &mut self.inner; }; };\n"};
    const auto with{
        [&](std::string_view source) { return warned(std::string{held} + std::string{source}); }};
    CHECK(with("pub const f = fn(o: &mut Outer): void { let b: [2]u8 = .{ 1, 2 }; "
               "o.get().text = b[0..1]; };") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pub const f = fn(o: &mut Outer): void { let b: [2]u8 = .{ 1, 2 }; "
               "let w = o.get(); w.text = b[0..1]; };") == std::vector{error::BORROW_OUTLIVED});
    CHECK(with("pub const f = fn(o: &mut Outer, s: []u8): void { o.get().text = s; };") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("pub const f = fn<'a>(o: &mut Outer<'a>, s: []'a u8): void { o.get().text = s; };")
              .empty());
}

TEST_CASE("No fix gives a type only some of its regions") {
    const auto found{analyzed("const Pair = struct<'x, 'y> { l: []'x u8, r: []'y u8 };\n"
                              "pub const f = fn(p: &mut Pair, s: []u8): void { p.l = s; };")};
    REQUIRE(found.warnings.size() == 1);
    CHECK(found.warnings.begin()->get_error() == error::UNDECLARED_OUTLIVES);
    CHECK(found.warnings.begin()->get_fixes().empty());
}

TEST_CASE("A type nested in itself many times over is analyzed quickly") {
    std::string source{"const S0 = struct { v: void };\n"};
    for (usize i{1}; i <= 40; ++i) {
        source += fmt::format("const S{0} = struct {{ a: S{1}, b: S{1} }};\n", i, i - 1);
    }
    CHECK(warned(source + "pub const f = fn(p: &S40): void { _ = p; };").empty());
}

TEST_CASE("Regions apart in a type argument stay apart through it") {
    CHECK(warned("pub const f = fn<'a, 'b>(x: struct { []'a u8, []'b u8 }): []'a u8 "
                 "{ return x.1; };") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(warned("pub const f = fn<'a, 'b>(x: struct { []'a u8, []'b u8 }): []'b u8 "
                 "{ return x.1; };")
              .empty());
}

TEST_CASE("What a closure captured may come back from a call of it") {
    CHECK(warned("pub const f = fn(): &i32 { let n: i32 = 1; let g = fn(): &i32 |&n| { return &n; "
                 "}; return g(); };") == std::vector{error::BORROW_OUTLIVED});
    CHECK(
        warned("pub const f = fn(x: &i32): &i32 { let g = fn(): &i32 { return x; }; return g(); };")
            .empty());
    CHECK(warned("pub const f = fn(x: &i32): &i32 { let n: i32 = 1; let g = fn<'a>(z: &'a i32): "
                 "&'a i32 |&n| { _ = n; return z; }; return g(x); };")
              .empty());
}

TEST_CASE("An impl borrows no longer than its interface says") {
    constexpr std::string_view iface{
        "const Pick = interface { const pick = fn(&self, o: &i32): &i32; "
        "const keep = fn(&self, w: &mut Words, s: []u8): void; };\nconst S = struct { n: i32 };\n"};
    const auto with{[&](std::string_view methods) {
        return warned(
            std::string{iface} + "impl Pick for S { " + std::string{methods} +
            " }\npub const f = fn(s: &S): &i32 { let p: &dyn Pick = s; return p.pick(&s.n); };");
    }};
    CHECK(with("const pick = fn(&self, o: &i32): &i32 { _ = o; return &self.n; };"
               "const keep = fn(&self, w: &mut Words, s: []u8): void { _ = self; _ = w; _ = s; };")
              .empty());
    CHECK(
        with("const pick = fn<'a>(&self, o: &'a i32): &'a i32 { _ = self; return o; };"
             "const keep = fn(&self, w: &mut Words, s: []u8): void { _ = self; _ = w; _ = s; };") ==
        std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(
        with("const pick = fn(&self, o: &i32): &i32 { _ = o; return &self.n; };"
             "const keep = fn<'a>(&self, w: &mut Words<'a>, s: []'a u8): void { _ = self; w.text = "
             "s; };") == std::vector{error::UNDECLARED_OUTLIVES});
}

TEST_CASE("An argument for a `'static` parameter lives as long as the program") {
    const auto             with{[](std::string_view body) {
        return warned(
            "const Shape = interface { pub const area = fn(&self): i32; }; "
            "const Side = struct<'r> { at: &'r i32 }; "
            "impl<'r> Shape for Side<'r> { pub const area = fn(&self): i32 { return *self.at; }; } "
            "const Unit = struct { n: i32 }; "
            "impl Shape for Unit { pub const area = fn(&self): i32 { return self.n; }; } "
            "const one = fn(): i32 { return 1; }; "
            "const ref = fn(n: &'static i32): i32 { return *n; }; "
            "const bound = fn<'a: 'static>(n: &'a i32): i32 { return *n; }; "
            "const text = fn(s: []'static u8): usize { return s.len; }; "
            "const run = fn(f: dyn (Fn(): i32 + 'static)): i32 { return f(); }; "
            "const object = fn(s: &dyn (Shape + 'static)): i32 { return s.area(); }; "
            "pub const check = fn(p: &i32, last: &'static i32): void { let n: i32 = 1; " +
            std::string{body} + " };");
    }};
    const std::string_view refused{GENERATE("_ = ref(&n);",
                                            "_ = ref(p);",
                                            "_ = bound(&n);",
                                            "let b: [2]u8 = .{ 1, 2 }; _ = text(b[..]);",
                                            "_ = run(fn(): i32 |&n| { return n; });",
                                            "let s: Side = .{ .at = &n }; _ = object(&s);")};
    CAPTURE(refused);
    CHECK(with(refused) == std::vector{error::UNDECLARED_OUTLIVES});

    const std::string_view accepted{GENERATE("_ = ref(last);",
                                             "_ = bound(last);",
                                             "_ = text(\"ab\");",
                                             "_ = run(one);",
                                             "_ = run(fn(): i32 |n| { return n; });",
                                             "let s: Side = .{ .at = last }; _ = object(&s);",
                                             "let u: Unit = .{ .n = n }; _ = object(&u);")};
    CAPTURE(accepted);
    CHECK(with(accepted).empty());
}

TEST_CASE("An argument that may end too early is reported where it is written") {
    constexpr std::string_view source{
        "const keep = fn(k: i32, n: &'static i32): i32 { return *n + k; };\n"
        "pub const f = fn(p: &i32): i32 { return keep(1, p); };"};
    const auto found{analyzed(source)};
    helpers::check_errors<sema::diagnostic>(found.errors);
    REQUIRE(found.warnings.size() == 1);
    const auto& warning{*found.warnings.begin()};
    const auto  at{UNWRAP(warning.location())};
    CHECK(at.line == static_cast<usize>(std::ranges::count(PRELUDE, '\n')) + 1);
    CHECK(at.column == 48);
    const auto settled{fixed(source)};
    CHECK(settled.contains("fn(p: &'static i32)"));
    CHECK(warned(settled).empty());
}

TEST_CASE("A call through `dyn` or a bound goes by what the interface says") {
    constexpr std::string_view iface{
        "const Pick = interface { const mine = fn(&self, o: &i32): &i32; "
        "const both = fn<'a>(&'a self, o: &'a i32): &'a i32; "
        "const keep = fn<'a>(&self, w: &mut Words<'a>, s: []'a u8): void; };\n"};
    for (const std::string_view taken : {"&dyn Pick", "&impl Pick"}) {
        CAPTURE(taken);
        const auto calls{[&](std::string_view result, std::string_view body) {
            // The bound's instance has to say as much as the interface does
            return warned(
                std::string{iface} +
                "const S = struct { n: i32 };\nimpl Pick for S { "
                "const mine = fn(&self, o: &i32): &i32 { _ = o; return &self.n; };"
                "const both = fn<'a>(&'a self, o: &'a i32): &'a i32 { _ = self; return o; };"
                "const keep = fn<'a>(&self, w: &mut Words<'a>, s: []'a u8): void { _ = self; "
                "w.text = s; }; }\nconst g = fn(p: " +
                std::string{taken} + ", w: &mut Words): " + std::string{result} + " { " +
                std::string{body} +
                " };\npub const f = fn(s: &S, w: &mut Words): void { _ = g(s, w); };");
        }};
        CHECK(calls("&i32", "_ = w; let n: i32 = 1; return p.mine(&n);").empty());
        CHECK(calls("&i32", "_ = w; let n: i32 = 1; return p.both(&n);") ==
              std::vector{error::BORROW_OUTLIVED});
        CHECK(calls("i32", "let b: [2]u8 = .{ 1, 2 }; p.keep(w, b[0..1]); return 1;") ==
              std::vector{error::BORROW_OUTLIVED});
    }
}

TEST_CASE("`-W regions` sets every warning of its family") {
    sema::warning_levels levels;
    CHECK(levels.set("regions", sema::warning_level::DENY));
    CHECK(levels.of(error::BORROW_OUTLIVED) == sema::warning_level::DENY);
    CHECK(levels.of(error::UNDECLARED_OUTLIVES) == sema::warning_level::DENY);
    CHECK(levels.of(error::UNUSED_MUT) == sema::warning_level::WARN);
}

} // namespace ghoti::tests
