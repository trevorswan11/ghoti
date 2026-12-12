#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/instruction.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/sema/error.hh"
#include "helpers/analysis.hh"
#include "helpers/astgen.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

TEST_CASE("Branch and control flow type checking") {
    SECTION("Valid if condition succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(cond: bool): i32 {
                if (cond) {
                    return 1;
                } else {
                    return 2;
                }
            };
        )");
    }

    SECTION("Valid while loop condition succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): i32 {
                let mut i: i32 = 0;
                while (i < 10) {
                    i += 1;
                }
                return i;
            };
        )");
    }

    SECTION("Valid match expression arms succeed") {
        helpers::expect_accepted(R"(
            const f = fn(x: i32): i32 {
                let y: i32 = match (x) {
                    1 => 10,
                    2 => 20,
                    _ => 30,
                };
                return y;
            };
        )");
    }

    SECTION("Match expression with unreachable arm succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(x: i32): i32 {
                let y: i32 = match (x) {
                    1 => 10,
                    _ => unreachable,
                };
                return y;
            };
        )");
    }

    SECTION("Match expression with mismatched arm types fails in type checker") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(x: i32): i32 {
                let y = match (x) {
                    1 => 10,
                    _ => true,
                };
                return y;
            };
        )",
            sema::diagnostic{"no peer type for 'comptime_int' and 'bool'",
                             sema::error::NO_PEER_TYPE,
                             std::pair{4UZ, 25UZ}});
    }
}

TEST_CASE("A plain (no-modifier) capture is always read-only") {
    SECTION("Array element, mutable array") {
        helpers::expect_compile_error(R"(
    pub const main = fn(): void {
        let mut arr = [_]mut i32{1, 2, 3, 4};
        for (arr) |v| { v = 0; }
    };)");
    }

    SECTION("Range counter") {
        helpers::expect_compile_error(R"(
    pub const main = fn(): void {
        for (0..4) |i| { i = 0; }
    };)");
    }
}

TEST_CASE("Attempted mutable capture of const value in capture clause") {
    SECTION("By const reference") {
        helpers::expect_compile_error(R"(
    pub const main = fn(): void {
        let arr = [_]i32{1, 2, 3, 4};
        for (arr) |&mut a| {}
    };)");
    }

    SECTION("By const pointer") {
        helpers::expect_compile_error(R"(
    pub const main = fn(): void {
        let arr = [_]i32{1, 2, 3, 4};
        for (arr) |^mut a| {}
    };)");
    }
}

TEST_CASE("Illegal usage of const capture") {
    SECTION("By const reference") {
        helpers::expect_compile_error(R"(
            const map = fn(comptime T: type, arr: []mut T, comptime Ctx: type, func: fn(x: T, c: Ctx): T, ctx: Ctx): void {
                for (arr) |&v| {
                    v = func(v, ctx);
                }
            };

            const MyCtx = struct { offset: i32 };

            pub const main = fn(): i32 {
                let arr = [_]mut i32{1, 2, 3, 4};
                map(i32, arr, MyCtx, fn(x: i32, ctx: MyCtx): i32 {
                    return x + ctx.offset;
                }, MyCtx{ .offset = 10 });
                return arr[0] + arr[1] + arr[2] + arr[3];
            };
        )");
    }

    SECTION("By const pointer") {
        helpers::expect_compile_error(R"(
        const map = fn(comptime T: type, arr: []mut T, comptime Ctx: type, func: fn(x: T, c: Ctx): T, ctx: Ctx): void {
            for (arr) |^v| {
                *v = func(*v, ctx);
            }
        };

        const MyCtx = struct { offset: i32 };

        pub const main = fn(): i32 {
            let arr = [_]mut i32{1, 2, 3, 4};
            map(i32, arr, MyCtx, fn(x: i32, ctx: MyCtx): i32 {
                return x + ctx.offset;
            }, MyCtx{ .offset = 10 });
            return arr[0] + arr[1] + arr[2] + arr[3];
        };)");
    }
}

TEST_CASE("Return statement type checking") {
    SECTION("Valid return in typed function succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): i32 {
                return 42;
            };
        )");
    }

    SECTION("Valid empty return in void function succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): void {
                return;
            };
        )");
    }

    SECTION("Implicit widening return succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(x: u8): u32 {
                return x;
            };
        )");
    }

    SECTION("Returning slice len succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(s: []u8): usize {
                return s.len;
            };
        )");
    }

    SECTION("Returning value from void function fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): void {
                return 42;
            };
        )",
            sema::diagnostic{"Return value of type 'comptime_int' is not assignable to function "
                             "return type 'void'",
                             sema::error::RETURN_TYPE_MISMATCH,
                             std::pair{2UZ, 16UZ}});
    }

    SECTION("Returning wrong type from typed function fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(): i32 {
                return true;
            };
        )",
            sema::diagnostic{
                "Return value of type 'bool' is not assignable to function return type 'i32' "
                "(conversion from 'bool' to 'i32' maps false/true to 0/1; use @intFromBool for an "
                "explicit conversion)",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{2UZ, 16UZ}});
    }

    SECTION("Conflicting return types in auto function runtime branches fails in Pass 4") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(c: bool): auto {
                if (c) {
                    return 1;
                } else {
                    return true;
                }
            };
        )",
            sema::diagnostic{
                "Return value of type 'bool' is not assignable to function return type 'i32' "
                "(conversion from 'bool' to 'i32' maps false/true to 0/1; use @intFromBool for an "
                "explicit conversion)",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{5UZ, 20UZ}});
    }

    SECTION("Comptime multi-type if branches succeed") {
        helpers::expect_accepted(R"(
            const f = fn(): auto {
                if comptime (true) {
                    return 42;
                } else {
                    return true;
                }
            };
        )");
    }

    SECTION("Unreachable expression in function body succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(x: i32): i32 {
                if (x > 0) {
                    return x;
                }
                unreachable;
            };
        )");
    }

    SECTION("Unreachable assigned to typed variable succeeds") {
        helpers::expect_accepted(R"(
            const f = fn(): i32 {
                let x: i32 = unreachable;
                return x;
            };
        )");
    }

    SECTION("Function missing return on code path fails") {
        helpers::expect_diagnostics(
            "const f = fn(): i32 {};",
            sema::diagnostic{
                "Function expecting return type 'i32' does not return a value on all code paths",
                sema::error::RETURN_TYPE_MISMATCH});
    }

    SECTION("Function if-branch missing return on code path fails") {
        helpers::expect_diagnostics(
            R"(
            const f = fn(cond: bool): i32 {
                if (cond) {
                    return 1;
                }
            };
        )",
            sema::diagnostic{
                "Function expecting return type 'i32' does not return a value on all code paths",
                sema::error::RETURN_TYPE_MISMATCH,
                std::pair{3UZ, 20UZ}});
    }
}

TEST_CASE("Complex label resolution") {
    helpers::expect_lowers("const a = l: do { let foo = 42; } while (blk: { break :blk false; });");
    helpers::expect_lowers(R"(
        let mut i: i32 = undefined;
        const a = outer: while (blk: { break :blk false; }) : (i += blk: {
            break :blk 42;
        }) {
            break :outer if (i == 42) 3 else blk: {
                let foo = 42;
                break :blk 42;
            };
        } else { let foo = 42; };
    )");
}

TEST_CASE("Unknown labels resolved") {
    const auto test_unknown_label = [](std::string_view name, usize col) -> void {
        helpers::expect_diagnostics(
            fmt::format("const f = fn(): void {{ for (0..2) |_| {{ {} :blk; }} }};", name),
            sema::diagnostic{
                fmt::format("Labeled {} statements must be used with a known label", name),
                sema::error::ILLEGAL_CONTROL_FLOW,
                std::pair{0UZ, col}});
    };

    test_unknown_label("break", 47);
    test_unknown_label("continue", 50);
}

TEST_CASE("A label can't share a name with the declaration it initializes") {
    const std::string_view body{GENERATE("let v = v: { break :v 3; };",
                                         "let v = (v: { break :v 3; });",
                                         "let v = 1 + (v: { break :nope 3; });")};
    CHECK(helpers::raised(fmt::format("const f = fn(): void {{ {} }};", body),
                          sema::error::SHADOWING_DECLARATION));
}

TEST_CASE("`return` supplies the implicit type for a bare initializer") {
    helpers::expect_accepted(R"(
        const Point = struct { x: i32, y: i32 };
        const make = fn(): Point { return .{ .x = 1, .y = 2 }; };
    )");
}

TEST_CASE("`return` implicit-init context flows through an `if` expression") {
    helpers::expect_accepted(R"(
        const Point = struct { x: i32, y: i32 };
        const pick = fn(b: bool): Point {
            return if (b) .{ .x = 1, .y = 2 }; else .{ .x = 3, .y = 4 };
        };
    )");
}

TEST_CASE("`return` implicit-init context flows through `match` arms") {
    helpers::expect_accepted(R"(
        const Tag = enum { a, b };
        const Point = struct { x: i32, y: i32 };
        const from_tag = fn(t: Tag): Point {
            return match (t) {
                .a => .{ .x = 1, .y = 2 },
                .b => .{ .x = 3, .y = 4 },
            };
        };
    )");
}

TEST_CASE("`return` implicit-init context flows through a labeled loop `break`") {
    helpers::expect_accepted(R"(
        const Point = struct { x: i32, y: i32 };
        const build = fn(): Point {
            let mut i: i32 = 0;
            return outer: loop {
                i += 1;
                if (i == 2) { break :outer .{ .x = 1, .y = 2 }; }
            };
        };
    )");
}

TEST_CASE("`return` supplies the implicit type for a bare `.variant`") {
    helpers::expect_accepted(R"(
        const Tag = enum { a, b, c };
        const last = fn(): Tag { return .c; };
    )");
}

TEST_CASE("a `match` arm value is not forced to the matcher type") {
    helpers::expect_diagnostics(
        R"(
        const Src = enum { a, b };
        const Dst = enum { x, y };
        const f = fn(s: Src): i32 {
            let d = match (s) { .a => .x, .b => .y };
            return match (d) { .x => 0, .y => 1 };
        };
    )",
        // The arms are enum literals, which a runtime `let` can't hold
        sema::diagnostic{"an enum literal only exists at compile time, so it cannot be stored in "
                         "a 'let' or 'let mut' binding; give the binding an enum type (`let x: "
                         "E = .name;`) or use 'const' instead",
                         sema::error::MUTABLE_TYPE_BINDING,
                         std::pair{4UZ, 12UZ}});
}

namespace {

// Whether resolving `source` produced at least one diagnostic with the given error code.
[[nodiscard]] auto has_error(std::string_view source, sema::error code) -> bool {
    const auto [codes, _]{helpers::resolve_diags(source)};
    return std::ranges::contains(codes, code);
}

} // namespace

TEST_CASE("A dropped non-void call result is an error under --unused-result=error") {
    CHECK(has_error(R"(
        const make = fn(): i32 { return 7; };
        pub const main = fn(): i32 {
            make();
            return 0;
        };
    )",
                    sema::error::UNUSED_RESULT));
}

TEST_CASE("A dropped non-call value is an error") {
    const auto with_main{[](std::string_view body) {
        return fmt::format(R"(
            const make = fn(): i32 {{ return 7; }};
            pub const main = fn(): i32 {{
                let mut r: i32 = 3;
                {}
                return r;
            }};
        )",
                           body);
    }};

    SECTION("a comparison mistyped for a compound assignment") {
        const auto out{helpers::resolve_diags(with_main("r >= 1;"))};
        CHECK(std::ranges::contains(out.codes, sema::error::UNUSED_RESULT));
        CHECK(out.message_contains("result of this expression is unused; bind it, or `_ =` it"));
    }
    SECTION("arithmetic") { CHECK(has_error(with_main("r + 1;"), sema::error::UNUSED_RESULT)); }
    SECTION("a unary operator") { CHECK(has_error(with_main("-r;"), sema::error::UNUSED_RESULT)); }
    SECTION("a bare name") { CHECK(has_error(with_main("r;"), sema::error::UNUSED_RESULT)); }
    SECTION("a literal") { CHECK(has_error(with_main("5;"), sema::error::UNUSED_RESULT)); }
    SECTION("a call result in an arm of an unused if") {
        CHECK(has_error(with_main("if (r > 0) make();"), sema::error::UNUSED_RESULT));
    }
    SECTION("a value in an arm of an unused match") {
        CHECK(has_error(with_main("match (r) { 0 => r + 1, _ => r = 2, };"),
                        sema::error::UNUSED_RESULT));
    }
}

TEST_CASE("@[discardable] is rejected where it cannot apply") {
    SECTION("on a non-function declaration") {
        CHECK(has_error("@[discardable] const X: i32 = 3;", sema::error::ILLEGAL_ATTRIBUTE));
    }
    SECTION("on a function that returns void") {
        CHECK(has_error("@[discardable] const f = fn(): void {};", sema::error::ILLEGAL_ATTRIBUTE));
    }
    SECTION("on a void function literal") {
        CHECK(has_error("const f = @[discardable] fn(): void {};", sema::error::ILLEGAL_ATTRIBUTE));
    }
}

TEST_CASE("A compile-time branch used as a value inside an unused statement's block") {
    const auto with_main{[](std::string_view body) {
        return fmt::format(R"(
            const pick = fn(comptime flag: bool, v: i32): i32 {{
                let mut r: i32 = 0;
                {}
                return r;
            }};
            pub const main = fn(): i32 {{ return pick(true, 7) + pick(false, 7); }};
        )",
                           body);
    }};
    const auto ok{[](const std::string& source) { helpers::expect_accepted(source); }};

    SECTION("an if comptime bound by a let") {
        ok(with_main("if (v > 0) { let x = if comptime (flag) v + 1 else v; r = x; }"));
    }
    SECTION("a match comptime bound by a let") {
        ok(with_main(
            "if (v > 0) { let x = match comptime (flag) { true => v + 1, false => v }; r = x; }"));
    }
    SECTION("the live arm of an unused if comptime is still checked") {
        CHECK(has_error(with_main("if (v > 0) { if comptime (flag) v + 1 else v; }"),
                        sema::error::UNUSED_RESULT));
    }
}

TEST_CASE("@[discardable] on an interface member covers its implementations") {
    constexpr std::string_view shapes{R"(
        const Closer = interface {
            @[discardable] pub const close = fn(&self): i32;
            pub const size = fn(&self): i32;
        };
        const File = struct { fd: i32 };
        impl Closer for File {
            pub const close = fn(&self): i32 { return self.fd; };
            pub const size = fn(&self): i32 { return 0; };
        }
    )"};
    const auto                 with_main{[&](std::string_view body) {
        return fmt::format("{}\npub const main = fn(): i32 {{ {} return 0; }};", shapes, body);
    }};

    SECTION("through a dyn receiver") {
        helpers::expect_accepted(with_main(R"(
            const f: File = .{ .fd = 1 };
            const c: &dyn Closer = &f;
            c.close();
        )"));
    }
    SECTION("on the concrete implementation") {
        helpers::expect_accepted(with_main(R"(
            const f: File = .{ .fd = 1 };
            f.close();
        )"));
    }
    SECTION("through an impl-bound parameter") {
        helpers::expect_accepted(fmt::format(R"({}
            const shut = fn(c: impl Closer): void {{ c.close(); }};
            pub const main = fn(): i32 {{
                let f: File = .{{ .fd = 1 }};
                shut(&f);
                return 0;
            }};
        )",
                                             shapes));
    }
    SECTION("a member without the attribute stays must-use") {
        CHECK(has_error(with_main(R"(
            const f: File = .{ .fd = 1 };
            const c: &dyn Closer = &f;
            c.size();
        )"),
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a function-only attribute is rejected on an interface member") {
        CHECK(has_error(R"(
            const I = interface { @[inline(.always)] const f = fn(&self): i32; };
        )",
                        sema::error::ILLEGAL_ATTRIBUTE));
    }
}

TEST_CASE("@[discardable(<comptime bool>)] gates the discard behavior on the condition") {
    const auto ok{[](std::string_view body) { helpers::expect_accepted(body); }};

    SECTION("a true condition allows the drop") {
        ok(R"(
            const ON = true;
            @[discardable(ON)] const log = fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )");
    }
    SECTION("a false condition keeps the must-use error") {
        CHECK(has_error(R"(
            const OFF = false;
            @[discardable(OFF)] const log = fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )",
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a false condition on a function literal keeps the must-use error") {
        CHECK(has_error(R"(
            const log = @[discardable(false)] fn(n: i32): i32 { return n; };
            pub const main = fn(): i32 { log(3); return 0; };
        )",
                        sema::error::UNUSED_RESULT));
    }
    SECTION("a non-boolean condition is an error") {
        CHECK(has_error("@[discardable(1 + 1)] const f = fn(): i32 { return 0; };",
                        sema::error::ILLEGAL_ATTRIBUTE));
    }
}

TEST_CASE("If statement and if-else branching") {
    auto ctx{helpers::checked_program(R"(
        const test_if = fn(x: i32): i32 {
            let mut res: i32 = 0;
            if (x > 0) {
                res = 1;
            } else {
                res = -1;
            }
            return res;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "test_if");

    // Expect at least 4 segments: entry (0), consequence (1), alternate (2), merge (3)
    REQUIRE(fn.get_segments().size() >= 4);

    const auto& entry_seg{*fn.get_segments()[0]};
    REQUIRE(entry_seg.has_terminator());
    const auto& term0{*entry_seg.get_instructions().back()};
    CHECK(term0.kind == gir::instruction_kind::COND_GOTO);
    CHECK(term0.true_segment == gir::segment_id{1});
    CHECK(term0.false_segment == gir::segment_id{2});

    // Consequence segment jumps to merge (3)
    const auto& cons_seg{*fn.get_segments()[1]};
    REQUIRE(cons_seg.has_terminator());
    const auto& term1{*cons_seg.get_instructions().back()};
    CHECK(term1.kind == gir::instruction_kind::GOTO);
    CHECK(term1.target_segment == gir::segment_id{3});

    // Alternate segment jumps to merge (3)
    const auto& alt_seg{*fn.get_segments()[2]};
    REQUIRE(alt_seg.has_terminator());
    const auto& term2{*alt_seg.get_instructions().back()};
    CHECK(term2.kind == gir::instruction_kind::GOTO);
    CHECK(term2.target_segment == gir::segment_id{3});

    // Merge segment returns
    const auto& merge_seg{*fn.get_segments()[3]};
    REQUIRE(merge_seg.has_terminator());
    const auto& term3{*merge_seg.get_instructions().back()};
    CHECK(term3.kind == gir::instruction_kind::RET);
}

TEST_CASE("If expression yielding value") {
    auto ctx{helpers::checked_program(R"(
        const choose = fn(c: bool, a: i32, b: i32): i32 {
            return if (c) a else b;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "choose");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("cond_goto param.0 seg 1, seg 2"));
    CHECK(dump_text.contains("goto seg 3"));
    CHECK(dump_text.contains("ret i32"));
}

TEST_CASE("Comptime if branching") {
    auto ctx{helpers::checked_program(R"(
        const test_comptime_if = fn(): i32 {
            if comptime (true) {
                return 42;
            } else {
                return 0;
            }
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};

    // Comptime folding should emit only active branch, no cond_goto
    REQUIRE(fn.get_segments().size() == 1);
    const auto& seg{UNWRAP(fn.get_segments()[0])};
    REQUIRE(seg.has_terminator());
    CHECK(seg.get_instructions().back()->kind == gir::instruction_kind::RET);
}

TEST_CASE("Comptime if error handling") {
    SECTION("Non-constant condition fails with COMPTIME_EVALUATION_FAILED") {
        const auto  found{helpers::analysis_diagnostics(R"(
            let test_dyn_comptime_if = fn(param: bool): i32 {
                if comptime (param) {
                    return 1;
                } else {
                    return 2;
                }
            };
        )")};
        const auto& diags{found.errors};
        REQUIRE_FALSE(diags.empty());
        CHECK(diags[0].get_error() == sema::error::COMPTIME_EVALUATION_FAILED);
    }

    SECTION("Non-boolean condition fails with TYPE_MISMATCH") {
        const auto  found{helpers::analysis_diagnostics(R"(
            const test_non_bool_comptime_if = fn(): i32 {
                if comptime (123) {
                    return 1;
                }
                return 0;
            };
        )")};
        const auto& diags{found.errors};
        REQUIRE_FALSE(diags.empty());
        CHECK(diags[0].get_error() == sema::error::TYPE_MISMATCH);
    }
}

TEST_CASE("While loop with condition, body, and break") {
    auto ctx{helpers::checked_program(R"(
        const count_up = fn(max: i32): i32 {
            let mut i: i32 = 0;
            while (i < max) {
                i += 1;
                if (i == 5) {
                    break;
                }
            }
            return i;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "count_up");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("cond_goto"));
    CHECK(dump_text.contains("goto seg"));
    CHECK(dump_text.contains("ret i32"));
}

TEST_CASE("While loop with continuation and else non_break") {
    auto ctx{helpers::checked_program(R"(
        const while_full = fn(limit: i32): i32 {
            let mut count: i32 = 0;
            let mut i: i32 = 0;
            while (i < limit) : (i += 1) {
                count += i;
            } else {
                count = -1;
            }
            return count;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "while_full");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("cond_goto"));
}

TEST_CASE("Do-while loop") {
    auto ctx{helpers::checked_program(R"(
        const test_do_while = fn(): i32 {
            let mut x: i32 = 0;
            do {
                x += 1;
            } while (x < 10);
            return x;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "test_do_while");

    // Body segment (1) is entered first, then cond_seg (2) jumps back to 1 or exits (3)
    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("goto seg 1"));
    CHECK(dump_text.contains("cond_goto"));
}

TEST_CASE("Infinite loop with break and continue") {
    auto ctx{helpers::checked_program(R"(
        const test_infinite = fn(): i32 {
            let mut count: i32 = 0;
            loop {
                count += 1;
                if (count < 5) {
                    continue;
                }
                if (count == 10) {
                    break;
                }
            }
            return count;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "test_infinite");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("goto seg 1"));
    CHECK(dump_text.contains("ret i32"));
}

TEST_CASE("Labeled GIR block yielding value via break") {
    auto ctx{helpers::checked_program(R"(
        const compute_labeled = fn(x: i32): i32 {
            let val = blk: {
                if (x > 0) {
                    break :blk 100;
                }
                break :blk 200;
            };
            return val;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "compute_labeled");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("store 100"));
    CHECK(dump_text.contains("store 200"));
    CHECK(dump_text.contains("ret i32"));
}

TEST_CASE("Labeled GIR nested loop break and continue") {
    auto ctx{helpers::checked_program(R"(
        const nested_loops = fn(): i32 {
            let mut count: i32 = 0;
            outer: for (0..5) |i| {
                for (0..5) |j| {
                    if (j == 2) {
                        continue :outer;
                    }
                    if (i == 3) {
                        break :outer;
                    }
                    count += 1;
                }
            }
            return count;
        };
    )")};

    auto& gir_mod{helpers::program_gir(*ctx)};

    REQUIRE(gir_mod.get_functions().size() == 1);
    const auto& fn{UNWRAP(gir_mod.get_functions()[0])};
    CHECK(fn.get_name() == "nested_loops");

    const auto dump_text{helpers::dump_gir(gir_mod)};
    CHECK(dump_text.contains("fn nested_loops() -> i32"));
}

TEST_CASE("A statement calling a noreturn function ends its path") {
    auto ctx{helpers::checked_program(R"(
        extern("c", "exit") const exit: fn(code: c_int): noreturn;
        const stop = fn(): i32 {
            exit(15);
        };
        const pick = fn(b: bool): i32 {
            if (b) { return 1; }
            exit(2);
        };
    )")};
    CHECK_FALSE(ctx->root_mod.is_poisoned());
}

TEST_CASE("An untyped value can't decide an inferred return type") {
    CHECK(helpers::raised("const f = fn(): auto { return .{ .a = 1 }; }; const x = f();",
                          sema::error::ILLEGAL_AUTO_USAGE));
    CHECK(helpers::raised("const f = fn(): auto { return .a; }; const x = f();",
                          sema::error::ILLEGAL_AUTO_USAGE));
}

TEST_CASE("A `comptime` block can't break out of a runtime loop") {
    CHECK(helpers::raised(R"(
        const f = fn(): i32 {
            for (0..3) |i| { comptime { break; } }
            return 1;
        };
    )",
                          sema::error::ILLEGAL_CONTROL_FLOW));
}

TEST_CASE("A mismatch between two types that print alike says they are different types") {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, std::string{R"(
import "other.gh" as other;
const Error = enum { mine };
pub const f = fn(): Error {
    return other.make();
};
)"});
    loader.add("other.gh",
               std::string{"pub const Error = enum { theirs };\n"
                           "pub const make = fn(): Error { return .theirs; };\n"});
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {})};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::RETURN_TYPE_MISMATCH);
    CHECK(found.errors[0].get_message().value_or("").ends_with(
        "; these are two different types named 'Error'"));
}

} // namespace ghoti::tests
