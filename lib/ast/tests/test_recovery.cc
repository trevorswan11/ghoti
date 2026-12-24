#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/dumper.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/stdlib.hh"
#include "support/arena.hh"
#include "support/string_utils.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

struct parsed {
    ghoti::arena arena;
    ast::AST     ast;
    usize        errors{0};
};

auto parse_into(parsed& out, std::string_view source, bool recover) -> void {
    ast::parser parser{source};
    if (recover) { parser.enable_recovery(); }
    out.errors = parser.consume(out.ast, out.arena).size();
}

// `!` for an unreadable expression, `!+` for one that kept the part that read
[[nodiscard]] auto unreadable_mark(const ast::AST& ast, ast::expr_handle expression)
    -> std::string_view {
    const auto error{ast.get_as_opt<ast::error_expr>(*expression)};
    return !error ? "" : error->partial ? "!+" : "!";
}

// One word for each statement: a declaration's name, with a mark where its value is unreadable
[[nodiscard]] auto shape_of(const ast::AST& ast, ast::node_id statement) -> std::string {
    if (const auto decl{ast.get_as_opt<ast::decl_stmt>(statement)}) {
        const auto name{ast.get_as<ast::identifier_expr>(decl->name).name};
        return fmt::format("{}{}{}",
                           name,
                           decl->explicit_type ? ":" : "",
                           decl->value ? unreadable_mark(ast, *decl->value) : "");
    }
    if (const auto expr{ast.get_as_opt<ast::expr_stmt>(statement)}) {
        const auto mark{unreadable_mark(ast, expr->expression)};
        return mark.empty() ? "expr" : std::string{mark};
    }
    if (ast.get_as_opt<ast::return_stmt>(statement)) { return "return"; }
    return "other";
}

// The top-level declarations, each function's body in braces after its name
[[nodiscard]] auto shape_of(const ast::AST& ast) -> std::string {
    std::vector<std::string> roots;
    for (const auto root : ast) {
        auto       shape{shape_of(ast, root)};
        const auto decl{ast.get_as_opt<ast::decl_stmt>(root)};
        const auto fn{decl && decl->value ? ast.get_as_opt<ast::function_expr>(**decl->value)
                                          : stdx::none};
        if (fn && fn->body) {
            std::vector<std::string> body;
            for (const auto statement : ast.get_as<ast::block_stmt>(*fn->body)) {
                body.emplace_back(shape_of(ast, *statement));
            }
            shape += fmt::format("{{{}}}", fmt::join(body, " "));
        }
        roots.emplace_back(std::move(shape));
    }
    return fmt::format("{}", fmt::join(roots, " "));
}

[[nodiscard]] auto dump_of(const ast::AST& ast) -> std::string {
    std::ostringstream out;
    ast::dumper{ast, out}.dump();
    return out.str();
}

} // namespace

TEST_CASE("A statement that fails costs its block only itself") {
    struct probe {
        std::string_view broken;
        std::string_view body;
        usize            errors{1};
    };
    const auto [broken, body, errors]{GENERATE(
        // A declaration that got as far as its name still declares it
        probe{"let b = a +;", "a b!+ c return"},
        probe{"let b: i32 = ;", "a b:! c return"},
        probe{"let b: = 1;", "a b! c return"},
        probe{"let b", "a b! c return"},
        probe{"let = 1;", "a ! c return"},
        probe{"foo(;", "a !+ c return"},
        probe{"a.;", "a !+ c return"},
        probe{"let b = a.;", "a b!+ c return"},
        probe{"a.", "a !+ c return"},
        probe{"let b = a.b.", "a b!+ c return"},
        probe{";", "a ! c return"},
        // An open bracket ends where a line starts no deeper than the statement
        probe{"foo(a,", "a ! c return"},
        probe{"let b = [1, 2", "a b! c return"},
        // Nothing in parentheses holds a `;`, so the statement ends there
        probe{"foo(a; let d = 3;", "a !+ d c return"},
        // A string left open ends with its line
        probe{"let b = \"open;", "a b! c return"},
        probe{"foo(\"open, a);", "a ! c return"},
        // A statement of several lines is skipped whole, and what its own block got wrong stays
        probe{"if (a) {\n        foo(;\n    } else garbage garbage\n", "a ! c return", 2})};
    CAPTURE(broken);

    const auto source{fmt::format("const f = fn(): i32 {{\n"
                                  "    let a = 1;\n"
                                  "    {}\n"
                                  "    let c = 2;\n"
                                  "    return a + c;\n"
                                  "}};\n"
                                  "const g = fn(): i32 {{ return f(); }};\n",
                                  broken)};
    parsed     recovering;
    parse_into(recovering, source, true);
    CHECK(recovering.errors == errors);
    CHECK(shape_of(recovering.ast) == fmt::format("f{{{}}} g{{return}}", body));

    // A build drops the declaration, as it always has
    parsed strict;
    parse_into(strict, source, false);
    CHECK(strict.errors == 1);
    CHECK_FALSE(shape_of(strict.ast).starts_with('f'));
}

TEST_CASE("Each failed statement of a block is reported once") {
    parsed out;
    parse_into(out,
               "const f = fn(): i32 {\n"
               "    let a = ;\n"
               "    foo(;\n"
               "    for (a) |x| { bar(; baz(x); }\n"
               "    return a;\n"
               "};\n",
               true);
    CHECK(out.errors == 3);
    CHECK(shape_of(out.ast) == "f{a! !+ expr return}");
}

TEST_CASE("A bracket left open on one line ends at the brace of the block around it") {
    parsed out;
    parse_into(out, "const f = fn(): void { foo(a, };\nconst g = 1;\n", true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == "f{!} g");
}

TEST_CASE("A failed top-level declaration keeps its name and what follows it") {
    struct probe {
        std::string_view source;
        std::string_view shape;
    };
    const auto [source, shape]{
        GENERATE(probe{"const x = foo(\nconst y = 2;\n", "x! y"},
                 probe{"const x: i32 = ;\nconst y = 2;\n", "x:! y"},
                 probe{"const x = fn(a: i32, : i32): void {};\nconst y = 2;\n", "x! y"},
                 // Nothing to name, so nothing is kept
                 probe{"const = 1;\nconst y = 2;\n", "y"},
                 probe{"garbage garbage\nconst y = 2;\n", "y"})};
    CAPTURE(source);

    parsed out;
    parse_into(out, source, true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == shape);
}

TEST_CASE("Text that ends inside a block keeps the block and what it holds") {
    parsed out;
    parse_into(out, "const a = 1;\nconst f = fn(): void {\n    let b = 2;\n", true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == "a f{b}");
}

TEST_CASE("Blocks left open where the text ends are reported once") {
    parsed out;
    parse_into(out, "const f = fn(): void {\n    if (a) {\n        while (b) {\n", true);
    CHECK(out.errors == 1);
}

TEST_CASE("A dot with no name yet and a call left open keep their statement, with one error") {
    struct probe {
        std::string_view broken;
        std::string_view body;
    };
    const auto [broken, body]{GENERATE(
        // The `.` stays an implicit access for analysis to say what it expects
        probe{"let b: T = .", "a b: c return"},
        probe{"b = .", "a expr c return"},
        // A call whose last argument ends the line is a call of the arguments written
        probe{"let b = foo(a", "a b c return"},
        probe{"let b = foo(a, .", "a b c return"},
        probe{"foo(.", "a expr c return"})};
    CAPTURE(broken);

    parsed out;
    parse_into(out,
               fmt::format("const f = fn(): i32 {{\n"
                           "    let a = 1;\n"
                           "    {}\n"
                           "    let c = 2;\n"
                           "    return a + c;\n"
                           "}};\n",
                           broken),
               true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == fmt::format("f{{{}}}", body));
    usize calls{0}, accesses{0};
    for ([[maybe_unused]] const auto id : out.ast.nodes_of<ast::call_expr>()) { ++calls; }
    for ([[maybe_unused]] const auto id : out.ast.nodes_of<ast::implicit_access_expr>()) {
        ++accesses;
    }
    CHECK(calls == (broken.contains("foo(") ? 1 : 0));
    CHECK(accesses == (broken.contains('.') ? 1 : 0));

    // A parser that doesn't recover still refuses both
    parsed strict;
    parse_into(
        strict, fmt::format("const f = fn(): i32 {{\n    {}\n    return 1;\n}};\n", broken), false);
    CHECK(strict.errors > 0);
}

TEST_CASE("A header with its body still to be written keeps what it reads, with one error") {
    struct probe {
        std::string_view broken;
        std::string_view next{"let c = 2;"};
        std::string_view shape{"c"};
        // Whether the statement after it reads as the body, as in text that parses
        bool takes_next{false};
    };
    const auto [broken, next, shape, takes_next]{
        GENERATE(probe{"if (a.)"},
                 probe{"if (a.b)"},
                 probe{"if (a"},
                 probe{"if (a."},
                 probe{"if (a.) |x|"},
                 probe{"if (a and a.)"},
                 probe{"if (a == .)"},
                 probe{"if comptime (a.)"},
                 probe{"if (a.);"},
                 probe{"if (a.)", "_ = a;", "other"},
                 probe{"if (a.)", "defer foo();", "other"},
                 // A statement that could be the branch isn't one unless it's indented as one
                 probe{"if (a.)", "foo();", "expr"},
                 probe{"if (a.)", "    foo();", "", true},
                 probe{"while (a.)"},
                 probe{"while (a.b"},
                 probe{"while (a) : (a.)"},
                 probe{"while (a.)", "foo();", "expr"},
                 probe{"blk: while (a.)"},
                 probe{"for (a.)"},
                 probe{"for (a, a."},
                 probe{"for (a.) |x|"},
                 probe{"for (a.)", "foo();", "expr"},
                 probe{"match (a.)"},
                 probe{"match (a.b"},
                 probe{"match (a.) {}"},
                 probe{"match (a.)", "foo();", "expr"})};
    CAPTURE(broken, next);

    parsed out;
    parse_into(out,
               fmt::format("const f = fn(): i32 {{\n"
                           "    let a = 1;\n"
                           "    {}\n"
                           "    {}\n"
                           "    return a;\n"
                           "}};\n",
                           broken,
                           next),
               true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) ==
          (takes_next ? "f{a expr return}" : fmt::format("f{{a !+ {} return}}", shape)));

    // At the end of its block, where only the `}` follows
    parsed last;
    parse_into(last, fmt::format("const f = fn(): void {{\n    {}\n}};\n", broken), true);
    CHECK(last.errors == 1);
    CHECK(shape_of(last.ast) == "f{!+}");

    // A parser that doesn't recover still refuses it
    parsed strict;
    parse_into(strict, fmt::format("const f = fn(): void {{\n    {}\n}};\n", broken), false);
    CHECK(strict.errors > 0);
}

TEST_CASE("A statement cut short in a function passed as an argument keeps the call") {
    const auto broken{GENERATE("a.", "let b = a.", "if (a.)", "while (a.)", "match (a.)")};
    CAPTURE(broken);

    parsed out;
    parse_into(out,
               fmt::format("const f = fn(): void {{\n"
                           "    run(fn(): void {{\n"
                           "        {}\n"
                           "        let c = 2;\n"
                           "    }});\n"
                           "    let d = 3;\n"
                           "}};\n",
                           broken),
               true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == "f{expr d}");
    usize kept{0};
    for (const auto id : out.ast.nodes_of<ast::error_expr>()) {
        if (out.ast.get_as<ast::error_expr>(id).partial) { ++kept; }
    }
    CHECK(kept > 0);
}

TEST_CASE("An `else if` with its body still to be written keeps the branches before it") {
    parsed out;
    parse_into(out,
               "const f = fn(): void {\n"
               "    if (a) {\n"
               "        foo();\n"
               "    } else if (a.)\n"
               "    let b = 1;\n"
               "};\n",
               true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == "f{expr b}");
}

TEST_CASE("A missing closing token is one error and nothing is lost") {
    struct probe {
        std::string_view broken;
        std::string_view body;
    };
    const auto [broken, body]{GENERATE(
        // A `;` is missing where the statement's line ends
        probe{"let b = a", "a b c return"},
        probe{"foo(a)", "a expr c return"},
        probe{"return a", "a return c return"},
        // A `)` or `]` is missing where the statement ends
        probe{"let b = (a + 1;", "a b c return"},
        probe{"let b = a[0;", "a b c return"},
        // A `}` is missing where a line belongs to the block around it
        probe{"if (a) {\n        let d = 1;", "a expr c return"},
        probe{"while (a) {\n        if (a) {\n            let d = 1;", "a expr c return"})};
    CAPTURE(broken);

    parsed out;
    parse_into(out,
               fmt::format("const f = fn(): i32 {{\n"
                           "    let a = 1;\n"
                           "    {}\n"
                           "    let c = 2;\n"
                           "    return a + c;\n"
                           "}};\n"
                           "const g = fn(): i32 {{ return f(); }};\n",
                           broken),
               true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == fmt::format("f{{{}}} g{{return}}", body));
}

TEST_CASE("A brace left open is closed where the indentation says it ends") {
    struct probe {
        std::string_view source;
        std::string_view shape;
    };
    const auto [source, shape]{GENERATE(
        // A function body
        probe{"const f = fn(): void {\n    let a = 1;\n\nconst g = 2;\n", "f{a} g"},
        // A block the function's own brace would otherwise close
        probe{"const f = fn(): void {\n    if (x) {\n        let a = 1;\n};\nconst g = 2;\n",
              "f{expr} g"},
        // A type's body
        probe{"const S = struct {\n    a: i32,\n    b: i32\n\nconst g = 2;\n", "S g"},
        probe{"const E = enum {\n    a,\n    b,\n\nconst g = 2;\n", "E g"},
        probe{"const S = struct {\n    a: i32,\n\n    const k = 1;\n\nconst g = 2;\n", "S g"})};
    CAPTURE(source);

    parsed out;
    parse_into(out, source, true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == shape);
}

TEST_CASE("Text that only ends too soon is not read by its indentation") {
    // Nothing follows the open block, so its statements stay where their braces put them
    parsed out;
    parse_into(out, "const f = fn(): void {\nlet a = 1;\nif (a) {\nlet b = 2;\n", true);
    CHECK(out.errors == 1);
    CHECK(shape_of(out.ast) == "f{a expr}");
}

TEST_CASE("Recovery changes nothing about text that parses") {
    const auto std_root{UNWRAP(mod::find_stdlib()).parent_path()};
    usize      files{0};
    for (const auto& entry : std::filesystem::recursive_directory_iterator{std_root}) {
        if (entry.path().extension() != ".gh") { continue; }
        std::ifstream in{entry.path(), std::ios::binary};
        const auto    source{string_utils::read_stream(in)};
        CAPTURE(entry.path().generic_string());

        parsed strict;
        parse_into(strict, source, false);
        parsed recovering;
        parse_into(recovering, source, true);
        REQUIRE(strict.errors == 0);
        REQUIRE(recovering.errors == 0);
        REQUIRE(dump_of(strict.ast) == dump_of(recovering.ast));
        ++files;
    }
    CHECK(files > 20);
}

} // namespace ghoti::tests
