#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

TEST_CASE("A `for` walks an array or a slice behind a reference (#1746)") {
    const std::string_view given{
        GENERATE("&xs", "&mut xs", "&whole", "&mut whole", "&\"\\x01\\x02\\x03\"")};
    const std::string_view when{GENERATE("run", "comptime run")};
    CAPTURE(given, when);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const run = fn(): i32 {{
            let mut xs = [_]u8{{ 1, 2, 3 }};
            let mut whole: []mut u8 = xs[..];
            _ = &mut whole;
            let r = {};
            let mut total: i32 = 0;
            for (r, 0..) |x, i| {{ total += x * @intCast(i32, i + 1); }}
            for (r) |&x| {{ total += x; }}
            return total;
        }};
        pub const main = fn(): i32 {{ return {}(); }};
    )",
                                               given,
                                               when)) == 14 + 6);
}

TEST_CASE("A loop over a `&mut` writes what it refers to") {
    const std::string_view when{GENERATE("run", "comptime run")};
    CAPTURE(when);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const add = fn(items: &mut [3]i32): void {{ for (items) |&mut x| {{ x += 10; }} }};
        const double = fn(items: &[]mut i32): void {{ for (items) |&mut x| {{ x *= 2; }} }};
        const run = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2, 3 }};
            add(&mut xs);
            let view: []mut i32 = xs[..];
            double(&view);
            return xs[0] + xs[1] + xs[2];
        }};
        pub const main = fn(): i32 {{ return {}(); }};
    )",
                                               when)) == 72);
}

TEST_CASE("A loop writes nothing through a reference that only reads") {
    const std::string_view body{
        GENERATE("const f = fn(items: &[3]i32): void { for (items) |&mut x| { x = 1; } };",
                 "const f = fn(items: &[]i32): void { for (items) |&mut x| { x = 1; } };",
                 "const f = fn(items: &mut []i32): void { for (items) |&mut x| { x = 1; } };")};
    CAPTURE(body);
    const auto found{helpers::type_check_diags(
        std::string{body} + "pub const main = fn(): i32 { let g = f; _ = g; return 0; };")};
    CHECK_FALSE(found.codes.empty());
}

TEST_CASE("A loop takes no item out of what a reference lends") {
    constexpr std::string_view held{R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
    )"};
    CHECK(helpers::raised(std::string{held} + R"(
        const f = fn(items: &[2]Held): i32 { let mut n: i32 = 0; for (items) |x| { n += x.v; } return n; };
        pub const main = fn(): i32 { let xs = [_]Held{ .{ .v = 1 }, .{ .v = 2 } }; return f(&xs); };
    )",
                          sema::error::MOVE_ONLY_COPY));
    CHECK(helpers::compile_and_run(std::string{held} + R"(
        const f = fn(items: &[2]Held): i32 { let mut n: i32 = 0; for (items) |&x| { n += x.v; } return n; };
        pub const main = fn(): i32 {
            let mut n: i32 = 0;
            { let xs = [_]Held{ .{ .v = 1 }, .{ .v = 2 } }; n = f(&xs); }
            return n * 10 + dropped;
        };
    )") == 33);
}

TEST_CASE("A generic loop takes an array or a reference to one") {
    CHECK(helpers::compile_and_run(R"(
        const sum = fn(items: auto): i32 { let mut n: i32 = 0; for (items) |x| { n += x; } return n; };
        const each = fn(items: auto): i32 { let mut n: i32 = 0; unroll for (items) |x| { n += x; } return n; };
        const XS = [_]i32{ 1, 2, 3 };
        pub const main = fn(): i32 {
            let ys = [_]i32{ 4, 5 };
            return sum(ys) + sum(&ys) + sum(ys[..]) + sum(&XS) + comptime each(&XS);
        };
    )") == 27 + 6 + 6);
}

TEST_CASE("A `mut?` method hands on a view it holds, or a slice of what it holds") {
    const std::string_view held{GENERATE("p: []'r mut i32|self.p",
                                         "p: []'r mut i32|self.p[0..3]",
                                         "p: [3]i32|self.p[..]",
                                         "p: [3]i32|self.p[0..3]",
                                         "p: [3]i32|&mut? self.p",
                                         "p: ^mut i32|@sliceFromPtr(self.p, 3)")};
    CAPTURE(held);
    const auto field{held.substr(0, held.find('|'))};
    const auto given{field.contains("[3]")    ? ".{ 1, 2, 3 }"
                     : field.contains("^mut") ? "^mut xs[0]"
                                              : "xs[..]"};
    const auto view{held.substr(held.find('|') + 1)};
    const auto program{[&](std::string_view use) {
        return fmt::format(R"(
            const L = struct{} {{ {}, pub const view = fn(&mut? self): []mut? i32 {{ return {}; }}; }};
            pub const main = fn(): i32 {{
                let mut xs = [_]i32{{ 1, 2, 3 }};
                _ = &mut xs;
                let mut l: L = .{{ .p = {} }};
                l.view()[1] = 7;
                let r: &L = &l;
                {}
                return r.view()[1] + r.view()[0];
            }};
        )",
                           field.contains("'r") ? "<'r>" : "",
                           field,
                           view,
                           given,
                           use);
    }};
    CHECK(helpers::compile_and_run(program("")) == 8);
    // Through a reference that only reads, the view only reads too
    CHECK(helpers::raised(program("r.view()[0] = 5;"), sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A `mut?` method can't hand on a view that only reads") {
    CHECK(helpers::raised(R"(
        const L = struct<'r> { p: []'r i32, pub const view = fn(&mut? self): []mut? i32 { return self.p; }; };
        pub const main = fn(): i32 { let xs = [_]i32{ 1 }; let l: L = .{ .p = xs[..] }; return l.view()[0]; };
    )",
                          sema::error::RETURN_TYPE_MISMATCH));
}

TEST_CASE("A loop at compile time reads the reference that a `let mut` holds") {
    const std::string_view when{GENERATE("run", "comptime run")};
    CAPTURE(when);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const run = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2, 3 }};
            let mut none = [_]i32{{9}};
            let mut whole: []mut i32 = xs[..];
            let mut other: []mut i32 = none[..];
            let mut r = &mut other;
            r = &mut whole;
            let mut total: i32 = 0;
            for (r) |&x| {{ total += x; }}
            for (r) |&mut x| {{ x += 1; }}
            for (r) |x| {{ total += x; }}
            return total;
        }};
        pub const main = fn(): i32 {{ return {}(); }};
    )",
                                               when)) == 6 + 9);
}

TEST_CASE("A `mut?` method hands on a pointer it holds") {
    constexpr std::string_view held{R"(
        const Cell = struct {
            p: ^mut i32,
            pub const at = fn(&mut? self): ^mut? i32 { return self.p; };
        };
    )"};
    CHECK(helpers::compile_and_run(fmt::format("{} pub const main = fn(): i32 {{ let mut v: i32 = "
                                               "1; let mut c = Cell{{ .p = ^mut v }};"
                                               "*c.at() = 5; let r = &c; return *r.at() + v; }};",
                                               held)) == 10);
    CHECK(helpers::raised(
        fmt::format(
            "{} pub const main = fn(): i32 {{ let mut v: i32 = 1; let c = Cell{{ .p = ^mut v }};"
            "let r = &c; *r.at() = 5; return v; }};",
            held),
        sema::error::ASSIGNMENT_TO_CONST));
}

TEST_CASE("A loop captures by reference what a borrow written in place leads to") {
    const std::string_view given{GENERATE("&mut xs", "id(&mut xs)", "xs[..]", "all(&mut xs)")};
    const std::string_view when{GENERATE("run", "comptime run")};
    CAPTURE(given, when);
    CHECK(helpers::compile_and_run(fmt::format(R"(
        const id = fn(xs: &mut [2]i32): &mut [2]i32 {{ return xs; }};
        const all = fn(xs: &mut [2]i32): []mut i32 {{ return xs[..]; }};
        const run = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            for ({}) |&mut x| {{ x += 1; }}
            let mut n: i32 = 0;
            for (&xs) |&x| {{ n = n * 10 + x; }}
            return n;
        }};
        pub const main = fn(): i32 {{ return {}(); }};
    )",
                                               given,
                                               when)) == 23);
    CHECK(helpers::raised(
        "pub const main = fn(): i32 { for ([_]i32{ 1 }) |&x| { _ = x; } return 0; };",
        sema::error::ILLEGAL_RVALUE_CAPTURE));
}

} // namespace ghoti::tests
