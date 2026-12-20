#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "compiler/sema/error.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("@src in a `@[track_caller]` function reports the call's place") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const line = fn(): u32 { return @src().line; };
        @[track_caller]
        const column = fn(): u32 { return @src().column; };

        test "the call's place" {
            @require(line() == 8);
            @require(column() == 22);
        }
    )") == 0);
}

TEST_CASE("A tracked function passes its own caller to the tracked functions it calls") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const line = fn(): u32 { return @src().line; };
        @[track_caller]
        const forwarded = fn(): u32 { return line(); };
        const untracked = fn(): u32 { return line(); };

        test "through a tracked caller" {
            @require(forwarded() == 9);
            @require(untracked() == 6);
        }
    )") == 0);
}

TEST_CASE("A tracked call is located at its leftmost operand") {
    CHECK(helpers::compile_and_run_tests(R"(
        const S = struct {
            x: u32,
            @[track_caller]
            pub const at = fn(): u32 { return @src().column; };
            @[track_caller]
            pub const of = fn(self): u32 { return @src().column + self.x; };
        };

        test "member calls" {
            let s: S = .{ .x = 0 };
            @require(S.at() == 22);
            @require(s.of() == 22);
        }
    )") == 0);
}

TEST_CASE("Each instance of a tracked generic reports its own call") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const line = fn(x: auto): u32 { _ = x; return @src().line; };

        test "instances" {
            @require(line(1) == 6);
            @require(line(true) == 7);
            @require(line(2) == 8);
        }
    )") == 0);
}

TEST_CASE("A tracked function run at compile time reports the call's place") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const line = fn(): u32 { return @src().line; };
        const at_compile_time = line();

        test "folded" {
            @require(at_compile_time == 4);
            const here = line();
            @require(here == 8);
        }
    )") == 0);
}

TEST_CASE("A default of @src() is the call's place") {
    CHECK(helpers::compile_and_run_tests(R"(
        const line = fn(loc: builtin.SourceLocation = @src()): u32 { return loc.line; };

        test "defaulted" {
            @require(line() == 5);
            @require(line(@src()) == 6);
        }
    )") == 0);
}

TEST_CASE("A tracked function's defaults are tracked too") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const line = fn(offset: u32 = 0): u32 { return @src().line + offset; };

        test "defaulted" {
            @require(line() == 6);
            @require(line(1) == 8);
        }
    )") == 0);
}

TEST_CASE("A tracked closure reports the call's place") {
    CHECK(helpers::compile_and_run_tests(R"(
        test "closure" {
            let base: u32 = 0;
            let line = @[track_caller] fn(): u32 |base| { return @src().line + base; };
            @require(line() == 5);
        }
    )") == 0);
}

TEST_CASE("Test checks in a tracked helper report the call's place") {
    CHECK(helpers::compile_and_run_tests(R"(
        let mut lines: u32 = 0;
        pub const expect_handler = fn(_: []u8, loc: builtin.SourceLocation): void {
            lines += loc.line;
        };
        pub const require_handler = fn(_: []u8, loc: builtin.SourceLocation): void {
            lines += loc.line * 100;
        };
        pub const skip_handler = fn(_: []u8, loc: builtin.SourceLocation): void {
            lines += loc.line * 10000;
        };

        @[track_caller, testing]
        const soft = fn(ok: bool): void { @expect(ok); };
        @[track_caller, testing]
        const hard = fn(ok: bool): void { @require(ok); };
        @[track_caller, testing]
        const skips = fn(): void { @skip(); };

        test "soft" { soft(false); }
        test "hard" { hard(false); }
        test "skips" { skips(); }
        test "counted" { @expect(lines == 20 + 2100 + 220000); }
    )") == 2);
}

TEST_CASE("A tracked function can't be used as a value") {
    const auto source{GENERATE(std::string_view{R"(
        @[track_caller]
        const f = fn(): u32 { return 1; };
        const call = fn(g: fn(): u32): u32 { return g(); };
        test "passed" { @expect(call(f) == 1); }
    )"},
                               std::string_view{R"(
        const N = interface { pub const v = fn(&self): u32; };
        const T = struct { a: u32 };
        impl N for T { @[track_caller] pub const v = fn(&self): u32 { return self.a; }; }
        const call = fn(n: &dyn N): u32 { return n.v(); };
        test "through dyn" { let t: T = .{ .a = 1 }; @expect(call(&t) == 1); }
    )"})};
    CHECK(helpers::raised(source, sema::error::TRACKED_FUNCTION_VALUE));
}

TEST_CASE("A tracked function bound to a local is still called directly") {
    CHECK(helpers::compile_and_run_tests(R"(
        @[track_caller]
        const f = fn(): u32 { return @src().line; };
        test "bound" {
            let g: fn(): u32 = f;
            @require(g() == 6);
        }
    )") == 0);
}

} // namespace ghoti::tests
