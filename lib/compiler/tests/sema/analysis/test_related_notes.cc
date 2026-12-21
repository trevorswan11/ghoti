#include <algorithm>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

auto check_note(std::string_view source, sema::error code, std::string_view text, usize line)
    -> void {
    const auto found{helpers::analysis_diagnostics(source)};
    const auto at{std::ranges::find_if(
        found.errors, [&](const sema::diagnostic& d) { return d.get_error() == code; })};
    REQUIRE(at != found.errors.end());
    const auto& notes{at->get_notes()};
    REQUIRE(notes.size() == 1);
    CHECK(notes[0].text == text);
    REQUIRE(notes[0].at);
    CHECK(notes[0].at->span.start.line == line);
}

} // namespace

TEST_CASE("A redeclaration and a shadowing name point at the earlier declaration") {
    check_note("const a = 1;\nconst b = 2;\nconst a = 3;",
               sema::error::IDENTIFIER_REDECLARATION,
               "previous declaration is here",
               0);
    check_note("const x = 1;\nconst f = fn(): i32 {\n    let x = 2;\n    return x;\n};",
               sema::error::SHADOWING_DECLARATION,
               "previous declaration is here",
               0);
}

TEST_CASE("A duplicate test name points at the first test") {
    check_note("test \"same\" {}\ntest \"other\" {}\ntest \"same\" {}",
               sema::error::DUPLICATE_TEST_NAME,
               "previous declaration is here",
               0);
}

TEST_CASE("A duplicate impl points at the first impl") {
    check_note(R"(const Show = interface { pub const show = fn(&self): i32; };
const S = struct { x: i32 };
impl Show for S { pub const show = fn(&self): i32 { return 1; }; }
impl Show for S { pub const show = fn(&self): i32 { return 2; }; }
pub const main = fn(): i32 { const s = S{ .x = 1 }; return s.show(); };)",
               sema::error::DUPLICATE_IMPL,
               "the first impl is here",
               2);
}

TEST_CASE("A duplicate inherent member points at the other member") {
    check_note(R"(const S = struct { x: i32 };
impl S { pub const get = fn(): i32 { return 1; }; }
impl S { pub const get = fn(): i32 { return 2; }; }
pub const main = fn(): i32 { return S.get(); };)",
               sema::error::DUPLICATE_MEMBER,
               "the other member is here",
               1);
}

TEST_CASE("A global's type error points at the early `break` that gave it its value") {
    SECTION("Indexed after a `break` out of nested loops") {
        check_note(R"(const map = blk: {
    let mut m: [4]u8 = @splat(0);
    for (0..2) |i| {
        for (0..2) |j| {
            if (i == j) break :blk i;
            m[i] = 1;
        }
    }
    break :blk m;
};
pub const main = fn(): u8 { return map[0]; };)",
                   sema::error::TYPE_MISMATCH,
                   "'map' took its value and type from this `break :blk`",
                   4);
    }

    SECTION("A field read after a `break` out of an inner block") {
        check_note(R"(const v = blk: {
    inner: {
        if (true) break :blk 5u32;
        break :inner;
    }
    break :blk [2]u8{ 1, 2 };
};
pub const main = fn(): u8 { return @intCast(v.len); };)",
                   sema::error::TYPE_MISMATCH,
                   "'v' took its value and type from this `break :blk`",
                   2);
    }

    SECTION("Not when the block's last `break` gave it") {
        const auto found{helpers::analysis_diagnostics(R"(
            const v = blk: {
                if (false) break :blk [2]u8{ 1, 2 };
                break :blk 5u32;
            };
            pub const main = fn(): u8 { return v[0]; };
        )")};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == sema::error::TYPE_MISMATCH);
        CHECK(found.errors[0].get_notes().empty());
    }

    SECTION("Not on an error in a member the access analyzes") {
        const auto found{helpers::analysis_diagnostics(R"(
            const A = struct { pub const value: u8 = true; };
            const B = struct { pub const value: u8 = 2; };
            const T = blk: {
                if (true) break :blk A;
                break :blk B;
            };
            pub const main = fn(): u8 { return T.value; };
        )")};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == sema::error::TYPE_MISMATCH);
        CHECK(found.errors[0].get_notes().empty());
    }

    SECTION("Not on an index of the wrong type") {
        const auto found{helpers::analysis_diagnostics(R"(
            const v = blk: {
                if (true) break :blk [2]u8{ 1, 2 };
                break :blk [2]u8{ 3, 4 };
            };
            pub const main = fn(): u8 { return v[true]; };
        )")};
        REQUIRE(found.errors.size() == 1);
        CHECK(found.errors[0].get_error() == sema::error::TYPE_MISMATCH);
        CHECK(found.errors[0].get_notes().empty());
    }
}

namespace {

// The errors of one kind a source reports
[[nodiscard]] auto errors_of(std::string_view source, sema::error code)
    -> std::vector<sema::diagnostic> {
    auto                          found{helpers::analysis_diagnostics(source)};
    std::vector<sema::diagnostic> matching;
    for (auto& d : found.errors) {
        if (d.get_error() == code) { matching.emplace_back(std::move(d)); }
    }
    return matching;
}

} // namespace

TEST_CASE("A `@compileError` in a function names the function") {
    SECTION("A plain function and a method") {
        const auto errors{errors_of(R"(
            const f = fn(comptime T: type): T { @compileError("no " ++ @typeName(T)); };
            const S = struct { const g = fn(): i32 { @compileError("in a method"); }; };
            pub const main = fn(): i32 { return f(i32) + S.g(); };
        )",
                                    sema::error::COMPILE_ERROR_REACHED)};
        REQUIRE(errors.size() == 2);
        CHECK(errors[0].get_error() == sema::error::COMPILE_ERROR_REACHED);
        CHECK(errors[1].get_error() == sema::error::COMPILE_ERROR_REACHED);
    }

    SECTION("Not at module level") {
        const auto errors{errors_of(R"(
            comptime { @compileError("at module level"); }
        )",
                                    sema::error::COMPILE_ERROR_REACHED)};
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].get_message() == "at module level");
    }
}

TEST_CASE("An error in a generic's instance points back through the calls that made it") {
    const auto errors{errors_of("const inner = fn(comptime T: type): T {\n"
                                "    @compileError(\"inner\");\n"
                                "};\n"
                                "const outer = fn(comptime T: type): T {\n"
                                "    return inner(T);\n"
                                "};\n"
                                "pub const main = fn(): i32 {\n"
                                "    return outer(i32);\n"
                                "};",
                                sema::error::COMPILE_ERROR_REACHED)};
    REQUIRE(errors.size() == 1);
    const auto& notes{errors[0].get_notes()};
    REQUIRE(notes.size() == 2);
    CHECK(notes[0].text == "in the instance of 'test.inner' called here");
    REQUIRE(notes[0].at);
    CHECK(notes[0].at->span.start.line == 4);
    CHECK(notes[1].text == "in the instance of 'test.outer' called here");
    REQUIRE(notes[1].at);
    CHECK(notes[1].at->span.start.line == 7);
}

TEST_CASE("A compile-time call note names a generic's instance by its source name") {
    const auto errors{errors_of(R"(
        const check = fn(comptime T: type, comptime n: usize): void {
            if comptime (n > 2) { @compileError("too many"); }
        };
        const run = fn(): i32 { comptime check(u8, 3); return 0; };
        pub const main = fn(): i32 { return run(); };
    )",
                                sema::error::COMPILE_ERROR_REACHED)};
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].get_error() == sema::error::COMPILE_ERROR_REACHED);
    const auto& notes{errors[0].get_notes()};
    REQUIRE_FALSE(notes.empty());
    CHECK(notes[0].text == "in the compile-time call to 'test.check'");
}

TEST_CASE("A `@compileError` stops the function that reached it") {
    const auto found{helpers::analysis_diagnostics(R"(
        const f = fn(comptime T: type): bool {
            @compileError("stop here");
            let x: T = true;
            return x;
        };
        pub const main = fn(): i32 { return if (f(i32)) 1 else 0; };
    )")};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::COMPILE_ERROR_REACHED);
}

} // namespace ghoti::tests
