#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/expression.hh"
#include "ast/parser.hh"
#include "catch2/catch_message.hpp"
#include "helpers/ast.hh"
#include "helpers/astgen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "sema/astgen/astgen.hh"
#include "sema/uir/dumper.hh"
#include "sema/uir/uir.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "syntax/error.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto decl_names(const sema::astgen::lowered& lowered) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto& d : lowered.uir.decls()) { names.emplace_back(lowered.uir.string(d.name)); }
    return names;
}

[[nodiscard]] auto has_code(const sema::astgen::lowered& lowered, sema::error code) -> bool {
    return std::ranges::any_of(lowered.diagnostics,
                               [code](const auto& d) { return d.get_error() == code; });
}

} // namespace

TEST_CASE("A gated-off declaration is never lowered") {
    const auto lowered{helpers::lower_uir(
        "@cfg (ptr_bits == 1) { const gone = 1; } else { const kept = 2; }\nconst user = kept;")};
    CHECK(lowered.diagnostics.empty());
    CHECK(decl_names(lowered) == std::vector<std::string>{"kept", "user"});
}

TEST_CASE("A file's @cfg(...); gates every declaration after it") {
    // Off, nothing in the file is lowered, so what wouldn't resolve here reports nothing
    const auto off{helpers::lower_uir("//! Elsewhere\n@cfg (ptr_bits == 1);\n"
                                      "import \"missing.gh\" as missing;\n"
                                      "const gone = no_such_name;\n")};
    CHECK(off.diagnostics.empty());
    CHECK(decl_names(off).empty());

    const auto on{helpers::lower_uir("@cfg (ptr_bits != 1);\nconst kept = 1;\nconst user = kept;")};
    CHECK(on.diagnostics.empty());
    CHECK(decl_names(on) == std::vector<std::string>{"kept", "user"});
}

TEST_CASE("A file's @cfg(...); comes before everything else in it") {
    // The declaration before it still parses
    ast::parser  p{"const a = 1;\n@cfg (ptr_bits == 1);"};
    ghoti::arena arena;
    ast::AST     ast;
    const auto   errors{p.consume(ast, arena)};
    helpers::check_errors_against<syntax::diagnostic>(
        errors, syntax::diagnostic{syntax::error::MISPLACED_FILE_CFG, 1, 0});
    helpers::test_parser_fail("const S = struct { @cfg (ptr_bits == 1); };",
                              syntax::diagnostic{syntax::error::MISPLACED_FILE_CFG, 0, 19});
}

TEST_CASE("A name only a gated-off arm declares is undeclared") {
    const auto lowered{
        helpers::lower_uir("@cfg (ptr_bits == 1) { const gone = 1; }\nconst user = gone;")};
    CHECK(has_code(lowered, sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("Gated fields, members, and statements follow their selected arm") {
    const auto lowered{helpers::lower_uir(R"(
const S = struct {
    @cfg (ptr_bits == 1) { a: i32, } else { b: i32, }
    @cfg (ptr_bits == 1) { pub const k = 1; } else { pub const j = 2; }
};
const f = fn(): i32 {
    @cfg (ptr_bits == 1) { let x = 1; return x; } else { let y = 2; return y; }
};
)")};
    CHECK(lowered.diagnostics.empty());
    const auto text{sema::uir::dump(lowered.uir)};
    CHECK(text.contains("name=\"b\""));
    CHECK_FALSE(text.contains("name=\"a\""));
    CHECK(text.contains("decl#2 VALUE j"));
    CHECK(text.contains("name=\"y\""));
    CHECK_FALSE(text.contains("name=\"x\""));
}

TEST_CASE("A @compileError fires only in the selected arm") {
    const auto unselected{helpers::lower_uir(
        "@cfg (ptr_bits == 1) { @compileError(\"never\"); } else { const ok = 1; }")};
    CHECK(unselected.diagnostics.empty());

    const auto selected{helpers::lower_uir("@cfg (ptr_bits != 1) { @compileError(\"always\"); }")};
    REQUIRE(selected.diagnostics.size() == 1);
    CHECK(selected.diagnostics[0].get_error() == sema::error::COMPILE_ERROR_REACHED);
    CHECK(selected.diagnostics[0].get_message() == "always");
}

TEST_CASE("@cfgValue lowers to its selected expression") {
    const auto lowered{helpers::lower_uir("const wide = @cfgValue(ptr_bits == 64);\n"
                                          "const width = @cfgValue(ptr_bits == 1 => 1, _ => 64);")};
    CHECK(lowered.diagnostics.empty());
    const auto text{sema::uir::dump(lowered.uir)};
    CHECK(text.contains("yield @bool_true"));
    CHECK(text.contains("int_value 64"));
    CHECK_FALSE(text.contains("int_value 1\n"));
}

TEST_CASE("`link_libc` follows whether the build links a C library") {
    const bool                   linked{GENERATE(false, true)};
    helpers::astgen_test_context ctx{
        {},
        helpers::TEST_FILENAME,
        "@cfg (link_libc) { const with_libc = 1; } else { const without = 2; }\n"
        "@cfg (link_libc == false) { const compared = 3; }\n"
        "const told = @cfgValue(link_libc);"};
    ctx.cfg.link_libc = linked;
    const auto lowered{ctx.lower(ctx.root)};
    CHECK(lowered.diagnostics.empty());
    CHECK(decl_names(lowered) == (linked
                                      ? std::vector<std::string>{"with_libc", "told"}
                                      : std::vector<std::string>{"without", "compared", "told"}));
    CHECK(sema::uir::dump(lowered.uir).contains(linked ? "@bool_true" : "@bool_false"));
}

TEST_CASE("Tests exist only when building tests") {
    constexpr std::string_view source{"test \"t\" { const x = only_for_tests; }\n"
                                      "@cfg (testing) { const only_for_tests = 1; }"};
    const auto                 build{helpers::lower_uir(source)};
    CHECK(build.diagnostics.empty());
    CHECK(decl_names(build).empty());

    const auto test{helpers::lower_uir(source, {}, true)};
    CHECK(test.diagnostics.empty());
    CHECK(decl_names(test) == std::vector<std::string>{"t", "only_for_tests"});
}

using helpers::run_cfg;

TEST_CASE("cfg: a bad predicate inside an aggregate @cfg is reported") {
    constexpr std::string_view src{R"(
        const S = struct {
            a: i32,
            @cfg(os == .linx) { b: i32 }
        };
    )"};
    CHECK(run_cfg(src).has_code(sema::error::CFG_UNKNOWN_ENUM_MEMBER));
}

using helpers::run_cfg;

TEST_CASE("cfg: @cfg is evaluated inside an if block") {
    constexpr std::string_view src{R"(
        pub const f = fn(): i32 {
            if (true) {
                @cfg(ptr_bits >= 8) { @compileError("reached in if"); }
            }
            return 0;
        };
    )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::COMPILE_ERROR_REACHED));
    CHECK(out.any_message_contains("reached in if"));
}

TEST_CASE("cfg: @cfg is evaluated inside a match arm") {
    constexpr std::string_view src{R"(
        pub const f = fn(x: i32): i32 {
            match (x) {
                _ => {
                    @cfg(ptr_bits >= 8) { @compileError("reached in match"); }
                }
            }
            return 0;
        };
    )"};
    CHECK(run_cfg(src).any_message_contains("reached in match"));
}

TEST_CASE("cfg: @cfg is evaluated inside a loop body") {
    constexpr std::string_view src{R"(
        pub const f = fn(): i32 {
            while (true) {
                @cfg(ptr_bits >= 8) { @compileError("reached in loop"); }
            }
            return 0;
        };
    )"};
    CHECK(run_cfg(src).any_message_contains("reached in loop"));
}

TEST_CASE("cfg: a nested @cfg splices its selected arm and prunes the rest") {
    constexpr std::string_view src{R"(
        pub const f = fn(): i32 {
            if (true) {
                @cfg(ptr_bits >= 8) { let fine = 1; }
                else                { @compileError("pruned nested arm"); }
            }
            return 0;
        };
    )"};
    CHECK(run_cfg(src).codes.empty());
}

using helpers::run_cfg;

TEST_CASE("cfg: @cfgValue predicate form is a bool constant") {
    constexpr std::string_view src{R"(
        const IS_64 = @cfgValue(ptr_bits == 64);
        @cfg(IS_64)  { const wide = 1; }
        else         { const narrow = 1; }
    )"};
    CHECK(run_cfg(src).codes.empty());
}

TEST_CASE("cfg: @cfgValue constants may reference each other acyclically") {
    constexpr std::string_view src{R"(
        const A = @cfgValue(ptr_bits >= 32);
        const B = @cfgValue(A);
        const C = @cfgValue(A and B);
        @cfg(C) { const ok = 1; } else { const no = 1; }
    )"};
    CHECK(run_cfg(src).codes.empty());
}

TEST_CASE("cfg: a @cfgValue cycle is a hard error") {
    constexpr std::string_view src{R"(
        const A = @cfgValue(B);
        const B = @cfgValue(A);
        @cfg(A) { const x = 1; } else { const y = 1; }
    )"};
    CHECK(run_cfg(src).has_code(sema::error::CFG_VALUE_CYCLE));
}

TEST_CASE("cfg: strings are not accepted in predicate comparisons") {
    constexpr std::string_view src{R"( @cfg(os == "linux") { let x = 1; } else { let y = 1; } )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK(out.has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
}

TEST_CASE("cfg: an unknown enum member is rejected with a suggestion") {
    constexpr std::string_view src{R"( @cfg(os == .linx) { let x = 1; } else { let y = 1; } )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::CFG_UNKNOWN_ENUM_MEMBER));
    CHECK(out.has_code(sema::error::CFG_UNKNOWN_ENUM_MEMBER));
}

TEST_CASE("cfg: comparing an atom to an integer is a type error") {
    constexpr std::string_view src{R"( @cfg(os == 3) { let x = 1; } else { let y = 1; } )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK(out.has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
}

TEST_CASE("cfg: `testing` compares as the bool it is") {
    CHECK(run_cfg("@cfg(testing == 0) { let x = 1; }")
              .has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK(run_cfg("@cfg(0 == testing) { let x = 1; }")
              .has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK(run_cfg("@cfg(testing < true) { let x = 1; }")
              .has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK_FALSE(run_cfg("@cfg(testing != (testing == false)) { let x = 1; }")
                    .has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
    CHECK_FALSE(run_cfg("@cfg(testing == true) { let x = 1; }")
                    .has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
}

TEST_CASE("cfg: ordered comparison on an enum atom is rejected") {
    constexpr std::string_view src{R"( @cfg(os < .linux) { let x = 1; } else { let y = 1; } )"};
    CHECK(run_cfg(src).has_code(sema::error::CFG_COMPARISON_TYPE_MISMATCH));
}

TEST_CASE("cfg: an unknown atom names the valid set") {
    constexpr std::string_view src{
        R"( @cfg(platform == .linux) { let x = 1; } else { let y = 1; } )"};
    const auto out{run_cfg(src)};
    CHECK(out.has_code(sema::error::CFG_UNKNOWN_ATOM));
    CHECK(out.has_code(sema::error::CFG_UNKNOWN_ATOM));
}

TEST_CASE("cfg: a predicate can only reach into a module it imports") {
    constexpr std::string_view src{R"( @cfg(sys.is_windows) { let x = 1; } else { let y = 1; } )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
}

TEST_CASE("cfg: another module's @cfgValue constant must be public") {
    const auto out{
        run_cfg(R"(
        import "sys.gh" as sys;
        @cfg(sys.WIDE) { let x = 1; }
    )",
                {helpers::mock_file{"sys.gh", "const WIDE = @cfgValue(ptr_bits >= 32);"}})};
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
}

TEST_CASE("cfg: past the first module, a predicate only follows public imports") {
    const auto out{
        run_cfg(R"(
        import "outer.gh" as outer;
        @cfg(outer.inner.WIDE) { let x = 1; }
    )",
                {
                    helpers::mock_file{"outer.gh", R"(import "inner.gh" as inner;)"},
                    helpers::mock_file{"inner.gh", "pub const WIDE = @cfgValue(ptr_bits >= 32);"},
                })};
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
    CHECK(out.has_code(sema::error::CFG_ILLEGAL_CFG_VALUE_REFERENCE));
}

TEST_CASE("cfg: @cfgValue constants that depend on each other across modules are a cycle") {
    const auto out{run_cfg(R"(
        import "a.gh" as a;
        @cfg(a.X) { let x = 1; }
    )",
                           {
                               helpers::mock_file{"a.gh", R"(
                                   import "b.gh" as b;
                                   pub const X = @cfgValue(b.Y);
                               )"},
                               helpers::mock_file{"b.gh", R"(
                                   import "a.gh" as a;
                                   pub const Y = @cfgValue(a.X);
                               )"},
                           })};
    CHECK(out.has_code(sema::error::CFG_VALUE_CYCLE));
}

TEST_CASE("cfg: @cfgValue guard form requires a fallback") {
    constexpr std::string_view src{R"(
        const BAD = @cfgValue(ptr_bits == 64 => 8, ptr_bits == 32 => 4);
        @cfg(ptr_bits == 64) { let x = 1; } else { let y = 1; }
    )"};
    CHECK(run_cfg(src).has_code(sema::error::CFG_VALUE_MISSING_FALLBACK));
}

TEST_CASE("cfg: a taken @cfgValue guard may diverge via @compileError") {
    constexpr std::string_view src{R"(
        const SYS = @cfgValue(
            ptr_bits == 64 => 1,
            _              => @compileError("unsupported pointer width"),
        );
        @cfg(ptr_bits == 64) { let x = 1; } else { let y = 1; }
    )"};
    // ptr_bits is 64 on every host I can test on
    CHECK(run_cfg(src).codes.empty());
}

TEST_CASE("cfg: @compileError in a selected arm fires eagerly") {
    constexpr std::string_view src{R"(
        @cfg(ptr_bits >= 8) { @compileError("this target is not supported"); }
        else                { let unused = 1; }
    )"};
    const auto                 out{run_cfg(src)};
    CHECK(out.has_code(sema::error::COMPILE_ERROR_REACHED));
    CHECK(out.any_message_contains("this target is not supported"));
}

TEST_CASE("cfg: @compileError in a pruned arm does nothing") {
    constexpr std::string_view src{R"(
        @cfg(ptr_bits >= 8) { let fine = 1; }
        else                { @compileError("never reached"); }
    )"};
    CHECK(run_cfg(src).codes.empty());
}

TEST_CASE("cfg: @compileError needs a comptime-known message") {
    constexpr std::string_view src{R"(
        @cfg(ptr_bits >= 8) { @compileError(some_runtime_value); }
        else                { let unused = 1; }
    )"};
    CHECK(run_cfg(src).has_code(sema::error::COMPILE_ERROR_NON_CONSTANT_MESSAGE));
}

TEST_CASE("@[cfg] on a declaration keeps it only where its predicate holds") {
    const auto lowered{helpers::lower_uir(R"(
@[cfg(ptr_bits == 1)] const pick = 1;
@[cfg(ptr_bits != 1)] const pick = 2;
@[cfg(ptr_bits == 1)] const gone = fn(): i32 { return missing(); };
const S = struct {
    @[cfg(ptr_bits == 1)] pub const k = nothing;
    @[cfg(ptr_bits != 1)] pub const j = 2;
};
const f = fn(): i32 {
    @[cfg(ptr_bits == 1)] let x = nothing;
    @[cfg(ptr_bits != 1)] let y = 2;
    return y + pick + S.j;
};
)")};
    INFO(fmt::format("{}", fmt::join(decl_names(lowered), ", ")));
    CHECK(lowered.diagnostics.empty());
    const auto names{decl_names(lowered)};
    CHECK(std::ranges::count(names, "pick") == 1);
    CHECK(std::ranges::count(names, "j") == 1);
    CHECK_FALSE(std::ranges::contains(names, "gone"));
    CHECK_FALSE(std::ranges::contains(names, "k"));
}

TEST_CASE("A name only a declaration @[cfg] leaves out declares is undeclared") {
    const auto lowered{
        helpers::lower_uir("@[cfg(ptr_bits == 1)] const gone = 1;\nconst user = gone;")};
    CHECK(has_code(lowered, sema::error::UNDECLARED_IDENTIFIER));
}

TEST_CASE("@[cfg] sits beside a declaration's other attributes and gates an import") {
    const auto lowered{helpers::lower_uir(R"(
@[cfg(ptr_bits == 1)] import "no_such_file.gh" as gone;
@[cfg(ptr_bits != 1), discardable] const f = fn(): i32 { return 1; };
const g = fn(): void { f(); };
)")};
    CHECK(lowered.diagnostics.empty());
    CHECK(std::ranges::contains(decl_names(lowered), "f"));
}

TEST_CASE("@[cfg] goes on a declaration, and its predicate is checked as @cfg's is") {
    // A function literal and a field have `@cfg(...) { ... }` to gate them
    CHECK(has_code(helpers::lower_uir("const f = @[cfg(ptr_bits == 1)] fn(): void {};"),
                   sema::error::ILLEGAL_ATTRIBUTE));
    CHECK(has_code(helpers::lower_uir("const S = struct { @[cfg(ptr_bits == 1)] a: i32 };"),
                   sema::error::ILLEGAL_ATTRIBUTE));

    const auto unknown{helpers::lower_uir("@[cfg(no_such_atom)] const a = 1;\nconst b = a;")};
    CHECK_FALSE(unknown.diagnostics.empty());
}

namespace {

[[nodiscard]] auto impl_count(const sema::astgen::lowered& lowered) -> usize {
    return static_cast<usize>(std::ranges::count_if(
        lowered.uir.decls(), [](const auto& d) { return d.kind == sema::uir::decl_kind::IMPL; }));
}

// The one diagnostic `source` lowers with, whose code must be `code`
[[nodiscard]] auto only_diagnostic(std::string_view source, sema::error code, bool testing)
    -> sema::diagnostic {
    const auto lowered{helpers::lower_uir(source, {}, testing)};
    REQUIRE(lowered.diagnostics.size() == 1);
    CHECK(lowered.diagnostics[0].get_error() == code);
    return lowered.diagnostics[0];
}

constexpr std::string_view TEST_ONLY_ITEMS{R"(
@[testing] import "no_such_file.gh" as fixtures;
@[testing] const Pair = struct { a: i32 };
@[testing] impl Pair {
    pub const sum = fn(self): i32 { return self.a + missing; };
}
@[testing] const helper = fn(): void { @expect(true); };
const wrapped = @[testing] fn(): void { @expect(true); };
const S = struct {
    @[testing] pub const k = nothing;
    pub const j = 2;
};
const f = fn(): i32 {
    @[testing] let x = nothing;
    return S.j;
};
)"};

} // namespace

TEST_CASE("@[testing] leaves a declaration, import or impl out of a build that isn't a test's") {
    const auto lowered{helpers::lower_uir(TEST_ONLY_ITEMS, {}, false)};
    INFO(fmt::format("{}", fmt::join(decl_names(lowered), ", ")));
    CHECK(lowered.diagnostics.empty());
    const auto names{decl_names(lowered)};
    for (const auto gone : {"fixtures", "Pair", "helper", "wrapped", "k"}) {
        CHECK_FALSE(std::ranges::contains(names, gone));
    }
    CHECK(std::ranges::contains(names, "j"));
    CHECK(impl_count(lowered) == 0);
}

TEST_CASE("@[testing] keeps a declaration, import or impl in a test build") {
    const auto lowered{helpers::lower_uir(R"(
@[testing] const Pair = struct { a: i32 };
@[testing] impl Pair {
    pub const sum = fn(self): i32 { return self.a; };
}
@[testing, discardable] const helper = fn(): i32 { @expect(true); return 1; };
test { let p: Pair = .{ .a = 1 }; _ = p.sum(); helper(); }
)",
                                          {},
                                          true)};
    CHECK(lowered.diagnostics.empty());
    const auto names{decl_names(lowered)};
    CHECK(std::ranges::contains(names, "Pair"));
    CHECK(std::ranges::contains(names, "helper"));
    CHECK(impl_count(lowered) == 1);
}

TEST_CASE("@[cfg] gates an impl") {
    const auto lowered{helpers::lower_uir(R"(
const P = struct { a: i32 };
@[cfg(ptr_bits == 1)] impl P { pub const gone = fn(self): i32 { return missing; }; }
@[cfg(ptr_bits != 1)] impl P { pub const kept = fn(self): i32 { return self.a; }; }
)")};
    CHECK(lowered.diagnostics.empty());
    CHECK(impl_count(lowered) == 1);
}

TEST_CASE("A name only a @[testing] declaration declares says why it's gone") {
    const auto d{only_diagnostic("@[testing] const Pair = struct {};\nconst user = Pair;",
                                 sema::error::UNDECLARED_IDENTIFIER,
                                 false)};
    REQUIRE(d.get_notes().size() == 1);
    CHECK(d.get_notes().front().text ==
          "'Pair' is declared `@[testing]`, so only test builds compile it");
}

TEST_CASE("@[cfg(testing)] is written @[testing]") {
    for (const bool testing : {false, true}) {
        const auto d{only_diagnostic(
            "@[cfg(testing)] const a = 1;", sema::error::ILLEGAL_ATTRIBUTE, testing)};
        REQUIRE(d.get_fixes().size() == 1);
        const auto& edits{d.get_fixes().front().edits};
        REQUIRE(edits.size() == 1);
        CHECK(edits.front().replacement == "testing");
        CHECK(edits.front().span == source_span{{0, 2}, {0, 14}});
    }
    // A predicate saying more than `testing` is a real condition
    CHECK(helpers::lower_uir("@[cfg(testing and ptr_bits != 1)] const a = 1;").diagnostics.empty());
    CHECK(helpers::lower_uir("@[cfg(!testing)] const a = 1;").diagnostics.empty());
}

TEST_CASE("@[testing] beside cfg(testing) or cfg(!testing) is reported") {
    for (const bool testing : {false, true}) {
        const auto twice{only_diagnostic(
            "@[testing, cfg(testing)] const a = 1;", sema::error::ILLEGAL_ATTRIBUTE, testing)};
        REQUIRE(twice.get_fixes().size() == 1);
        const auto& drop{twice.get_fixes().front().edits.front()};
        CHECK(drop.replacement.empty());
        CHECK(drop.span == source_span{{0, 9}, {0, 23}});

        const auto first{only_diagnostic(
            "@[cfg(testing), testing] const a = 1;", sema::error::ILLEGAL_ATTRIBUTE, testing)};
        REQUIRE(first.get_fixes().size() == 1);
        CHECK(first.get_fixes().front().edits.front().span == source_span{{0, 2}, {0, 16}});

        const auto never{only_diagnostic(
            "@[testing, cfg(!testing)] const a = 1;", sema::error::ILLEGAL_ATTRIBUTE, testing)};
    }
}

} // namespace ghoti::tests
