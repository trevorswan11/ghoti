#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

using sema::error;

TEST_CASE("`@refFromPtr` refers to what a pointer points to, as mutable as the pointer") {
    CHECK(helpers::compile_and_run(R"(
        const Point = struct { x: i32, pub const bump = fn(&mut self): void { self.x += 1; }; };
        const read = fn(p: &Point): i32 { return p.x; };
        const write = fn(p: &mut Point): void { p.x += 10; };

        pub const main = fn(): i32 {
            let mut p: Point = .{ .x = 1 };
            let raw = ^mut p;
            let r = @refFromPtr(raw);
            r.x = 20;
            write(@refFromPtr(raw));
            raw.bump();
            let fixed: ^Point = raw;
            let mut xs: [2]i32 = .{ 5, 6 };
            let second = @refFromPtr(^mut xs[0] + 1);
            return read(@refFromPtr(fixed)) + second;
        };
    )") == 37);
}

TEST_CASE("`@refFromPtr` works at compile time") {
    CHECK(helpers::compile_and_run(R"(
        const twice = fn(): i32 {
            let mut x: i32 = 4;
            let r = @refFromPtr(^mut x);
            r = 8;
            return x + r;
        };
        const N = twice();
        pub const main = fn(): i32 { return N; };
    )") == 16);
}

TEST_CASE("`&*p` and `&mut *p` of a raw pointer are errors that offer `@refFromPtr`") {
    const auto [written, fixed]{GENERATE(table<std::string_view, std::string_view>(
        {{"&*p", "@refFromPtr(p)"},
         {"&mut *p", "@refFromPtr(p)"},
         {"&mut *(p + 1)", "@refFromPtr(p + 1)"},
         {"&*(@ptrCast(^i32, p) + 1)", "@refFromPtr(@ptrCast(^i32, p) + 1)"},
         {"&*@ptrCast(^i32, p)", "@refFromPtr(@ptrCast(^i32, p))"}}))};
    const auto source{
        fmt::format("pub const f = fn(p: ^mut i32): void {{ let r = {}; _ = r; }};", written)};
    const auto found{helpers::analysis_diagnostics(source).errors};
    REQUIRE(found.size() == 1);
    CHECK(found[0].get_error() == error::UNMARKED_REF_FROM_PTR);
    REQUIRE(found[0].get_fixes().size() == 1);
    const auto& edit{found[0].get_fixes().front().edits.front()};
    CHECK(edit.replacement == fixed);
    CHECK(source.substr(edit.span.start.column, edit.span.end.column - edit.span.start.column) ==
          written);
}

TEST_CASE("Borrowing again through a reference needs no mark") {
    helpers::expect_accepted(R"(
        const g = fn(x: &mut i32): void { x = 1; };
        pub const f = fn(x: &mut i32): void { g(&mut *x); };
    )");
}

TEST_CASE("`@refFromPtr` of anything but a raw pointer is an error") {
    const auto* argument{GENERATE("x", "&x", "i32")};
    CHECK(helpers::raised(
        fmt::format("pub const f = fn(): void {{ let x: i32 = 1; _ = x; _ = @refFromPtr({}); }};",
                    argument),
        error::TYPE_MISMATCH));
    CHECK(helpers::raised("pub const f = fn(p: ^i32): void { _ = @refFromPtr(p, p); };",
                          error::ARITY_MISMATCH));
}

} // namespace ghoti::tests
