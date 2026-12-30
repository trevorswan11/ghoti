#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// A reader that holds a list and a slice of it, both under one region
constexpr std::string_view READER{R"(
    const Buf = struct {
        p: ^mut i32,
        n: i32,
        @[invalidates] pub const grow = fn(&mut self): void { self.n += 1; self.items()[0] = self.n; };
        pub const items = fn(&mut? self): []mut? i32 { return @sliceFromPtr(self.p, 2); };
    };
    const E = enum { FULL };
    const Res = builtin.Result;
    const Reader = struct<'r> {
        buf: &'r mut Buf,
        cur: []'r i32,
        n: i32,
        pub const fill = fn(&mut self): void { self.buf.grow(); self.cur = self.buf.items(); };
        pub const via = fn(&mut self): void { self.fill(); };
        pub const point = fn(&mut self, c: bool): void { if (c) { self.cur = self.buf.items(); } };
        pub const next = fn(&mut self): i32 {
            if (self.n == 0) { self.buf.grow(); self.cur = self.buf.items(); }
            return self.cur[0];
        };
        // Leaves the slice as it was where it fails
        pub const attempt = fn(&mut self): Res(void, E) {
            self.buf.grow();
            if (self.n == 9) return .err(.FULL);
            self.cur = self.buf.items();
            return .ok({});
        };
        pub const passes = fn(&mut self): Res(i32, E) { self.attempt()?; return .ok(self.cur[0]); };
        pub const grow = fn(&mut self): void { self.buf.grow(); };
        pub const stale = fn(&mut self): i32 { self.buf.grow(); return self.cur[0]; };
        pub const later = fn(&mut self): i32 { self.grow(); return self.read(); };
        pub const both = fn(&mut self): i32 { self.grow(); self.fill(); return self.read(); };
        pub const clear = fn(&mut self): void { self.grow(); self.cur = NONE[..]; };
        pub const take = fn(&mut self): []'r i32 { self.fill(); return self.cur; };
        pub const read = fn(&self): i32 { return self.cur[0]; };
    };
    const NONE = [_]i32{ 90, 91 };
    const fill = fn(r: &mut Reader): void { r.buf.grow(); r.cur = r.buf.items(); };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 5 }};
            let mut r: Reader = .{{ .buf = &mut b, .cur = NONE[..], .n = 0 }};
            _ = &mut r;
            {}
        }};
    )",
                       READER,
                       body);
}

} // namespace

TEST_CASE("A slice that a method leaves in its struct ends with what it lies in (#1801)") {
    const std::string_view filled{GENERATE("r.fill();",
                                           "r.via();",
                                           "fill(&mut r);",
                                           "r.point(true);",
                                           "_ = r.next();",
                                           "r.attempt()!;",
                                           "_ = r.take();",
                                           "r.cur = b.items();",
                                           "let p = &mut r; p.fill();",
                                           "for (0..2) |_| { r.fill(); }")};
    const std::string_view changed{
        GENERATE("b.grow();", "r.buf.grow();", "r.grow();", "if (r.n == 0) { b.grow(); }")};
    const std::string_view used{GENERATE("r.cur[0]", "r.read()", "r.stale()", "r.later()")};
    CAPTURE(filled, changed, used);
    CHECK(helpers::raised(program(fmt::format("{} {} return {};", filled, changed, used)),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A method that fills its struct again leaves nothing stale") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"r.fill(); r.fill(); return r.cur[0];", 7},
        {"r.via(); r.via(); return r.read();", 7},
        {"fill(&mut r); fill(&mut r); return r.cur[0];", 7},
        {"for (0..3) |_| { r.fill(); r.n = r.cur[0]; } return r.n;", 8},
        {"_ = r.next(); _ = r.next(); return r.cur[0];", 7},
        {"r.attempt()!; r.attempt()!; return r.cur[0];", 7},
        {"_ = r.passes()!; return r.passes()!;", 7},
        {"let p = &mut r; p.fill(); p.fill(); return p.cur[0] + r.cur[0];", 14},
        {"r.fill(); _ = r.both(); return r.both();", 10},
        {"r.fill(); r.clear(); return r.cur[0];", 90},
        {"r.fill(); r.point(true); r.fill(); r.point(false); return r.cur[0];", 7},
        {"r.fill(); r.fill(); return r.take()[0];", 8},
        // One that never points into the buffer isn't told of it
        {"b.grow(); return r.stale();", 90},
        {"b.grow(); return r.later();", 90},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("A stale field asks nothing of the ones beside it") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"r.fill(); b.grow(); return r.buf.items()[0];", 7},
        {"r.fill(); b.grow(); r.buf.grow(); return r.buf.n;", 8},
        {"r.cur = b.items(); b.grow(); r.cur = b.items(); return r.cur[0];", 6},
        // Storing in it makes the whole usable again
        {"r.fill(); b.grow(); r.cur = NONE[..]; r.fill(); return r.cur[0];", 8},
        {"r.fill(); r.grow(); r.cur = NONE[..]; return r.read();", 90},
        {"let mut q: Reader = .{ .buf = &mut b, .cur = b.items(), .n = 0 }; q.fill();"
         "return q.cur[0];",
         6},
        {"let mut q: Reader = .{ .buf = &mut b, .cur = b.items(), .n = 0 }; b.grow();"
         "return q.buf.n;",
         6},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("Filling a struct again ends what was taken from it before") {
    const std::string_view body{GENERATE(
        "r.fill(); let c = r.cur; r.fill(); return c[0];",
        "let c = r.take(); r.fill(); return c[0];",
        "r.attempt()!; let c = r.cur; r.attempt()!; return c[0];",
        // Where filling it failed, it is as it was
        "r.fill(); match (r.attempt()) { .ok => {}, .err(|_|) => { return r.cur[0]; } } return 0;",
        "r.fill(); _ = r.attempt(); return r.cur[0];",
        // The whole is what a method is given, whatever it goes on to do
        "r.fill(); b.grow(); r.fill(); return 0;",
        "r.fill(); for (0..2) |_| { _ = r.cur[0]; r.grow(); } return 0;")};
    CAPTURE(body);
    CHECK(helpers::raised(program(body), sema::error::BORROW_OUTLIVED));
}

} // namespace ghoti::tests
