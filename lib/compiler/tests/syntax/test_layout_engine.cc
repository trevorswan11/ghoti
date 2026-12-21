#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/syntax/doc.hh"
#include "compiler/syntax/layout_engine.hh"
#include "helpers/common.hh"
#include "helpers/formatter.hh"

namespace ghoti::tests {

namespace docs = syntax::docs;

TEST_CASE("layout_engine renders plain text verbatim") {
    syntax::doc_manager m;
    CHECK(helpers::render_docs(m, m.add<docs::text>("hello")) == "hello");
}

TEST_CASE("layout_engine renders concat children in order") {
    syntax::doc_manager m;
    const auto          root{m.add<docs::concat>(
        helpers::make_vector<syntax::doc_id>(m.add<docs::text>("foo"), m.add<docs::text>("bar")))};
    CHECK(helpers::render_docs(m, root) == "foobar");
}

TEST_CASE("layout_engine indent only shifts lines that break after it") {
    syntax::doc_manager m;
    const auto          body{m.add<docs::concat>(
        helpers::make_vector<syntax::doc_id>(m.add<docs::hard_line>(), m.add<docs::text>("x")))};
    const auto          root{m.add<docs::indent>(body)};
    CHECK(helpers::render_docs(m, root) == "\n    x");
}

TEST_CASE("layout_engine indent width follows indent_spaces") {
    syntax::doc_manager m;
    const auto          body{m.add<docs::concat>(
        helpers::make_vector<syntax::doc_id>(m.add<docs::hard_line>(), m.add<docs::text>("x")))};
    const auto          root{m.add<docs::indent>(body)};
    CHECK(helpers::render_docs(m, root, 100, 2) == "\n  x");
}

TEST_CASE("layout_engine nested indents accumulate one level each") {
    syntax::doc_manager m;
    const auto          innermost{m.add<docs::concat>(
        helpers::make_vector<syntax::doc_id>(m.add<docs::hard_line>(), m.add<docs::text>("x")))};
    const auto          inner{m.add<docs::indent>(innermost)};
    const auto          root{m.add<docs::indent>(inner)};
    CHECK(helpers::render_docs(m, root) == "\n        x");
}

TEST_CASE("layout_engine writes no trailing whitespace on a blank line between indented content") {
    syntax::doc_manager m;
    const auto          body{
        m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(m.add<docs::hard_line>(),
                                                                 m.add<docs::text>("a"),
                                                                 m.add<docs::hard_line>(),
                                                                 m.add<docs::hard_line>(),
                                                                 m.add<docs::text>("b")))};
    const auto root{m.add<docs::indent>(body)};
    CHECK(helpers::render_docs(m, root) == "\n    a\n\n    b");
}

TEST_CASE("layout_engine leaves no dangling indentation after a trailing break") {
    syntax::doc_manager m;
    const auto          body{m.add<docs::concat>(
        helpers::make_vector<syntax::doc_id>(m.add<docs::text>("x"), m.add<docs::hard_line>()))};
    const auto          root{m.add<docs::indent>(body)};
    CHECK(helpers::render_docs(m, root) == "x\n");
}

TEST_CASE("layout_engine keeps a group flat when its content fits max_width") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("a"), m.add<docs::line_or_space>(", "), m.add<docs::text>("b")))};
    const auto          root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 100) == "a, b");
}

TEST_CASE("layout_engine breaks a group whose flat form overflows max_width") {
    syntax::doc_manager m;
    const auto          inner{
        m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(m.add<docs::text>("aaaaaaaaaa"),
                                                                 m.add<docs::line_or_space>(", "),
                                                                 m.add<docs::text>("bbbbbbbbbb")))};
    const auto root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 15) == "aaaaaaaaaa\nbbbbbbbbbb");
}

TEST_CASE("layout_engine force_break always breaks a group even if it would fit") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("a"), m.add<docs::line_or_space>(", "), m.add<docs::text>("b")))};
    const auto          root{m.add<docs::group>(inner, true)};
    CHECK(helpers::render_docs(m, root, 100) == "a\nb");
}

TEST_CASE("layout_engine soft_line disappears when its group stays flat") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("a"), m.add<docs::soft_line>(), m.add<docs::text>("b")))};
    const auto          root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 100) == "ab");
}

TEST_CASE("layout_engine soft_line becomes a break when its group breaks") {
    syntax::doc_manager m;
    const auto          inner{
        m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(m.add<docs::text>("aaaaaaaaaa"),
                                                                 m.add<docs::soft_line>(),
                                                                 m.add<docs::text>("bbbbbbbbbb")))};
    const auto root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 15) == "aaaaaaaaaa\nbbbbbbbbbb");
}

TEST_CASE("layout_engine hard_line always breaks, even inside a group that otherwise fits") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("a"), m.add<docs::hard_line>(), m.add<docs::text>("b")))};
    const auto          root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 100) == "a\nb");
}

TEST_CASE("layout_engine lets a nested group stay flat while its parent breaks") {
    syntax::doc_manager m;
    const auto          inner_group{m.add<docs::group>(
        m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
            m.add<docs::text>("x"), m.add<docs::line_or_space>(" "), m.add<docs::text>("y"))),
        false)};
    const auto          outer{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("aaaaaaaaaa"), m.add<docs::line_or_space>(", "), inner_group))};
    const auto          root{m.add<docs::group>(outer, false)};

    CHECK(helpers::render_docs(m, root, 14) == "aaaaaaaaaa\nx y");
}

TEST_CASE("layout_engine align shifts the indent level of its child by the current column") {
    syntax::doc_manager m;
    const auto          label{m.add<docs::text>("key: ")};
    const auto          aligned_body{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::hard_line>(), m.add<docs::text>("value")))};
    const auto          aligned{m.add<docs::align>(aligned_body, static_cast<u16>(0))};
    const auto root{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(label, aligned))};

    CHECK(helpers::render_docs(m, root) == fmt::format("key: \n{:{}}value", "", 5));
}

TEST_CASE("layout_engine if_break takes the flat child while its group fits") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("a"),
        m.add<docs::if_break>(m.add<docs::text>(","), m.add<docs::text>("")),
        m.add<docs::soft_line>(),
        m.add<docs::text>("b")))};
    const auto          root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 100) == "ab");
}

TEST_CASE("layout_engine if_break takes the broken child once its group breaks") {
    syntax::doc_manager m;
    const auto          inner{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
        m.add<docs::text>("aaaaaaaaaa"),
        m.add<docs::if_break>(m.add<docs::text>(","), m.add<docs::text>("")),
        m.add<docs::soft_line>(),
        m.add<docs::text>("bbbbbbbbbb")))};
    const auto          root{m.add<docs::group>(inner, false)};
    CHECK(helpers::render_docs(m, root, 15) == "aaaaaaaaaa,\nbbbbbbbbbb");
}

TEST_CASE("layout_engine renders all doc_manager roots in sequence") {
    syntax::doc_manager m;
    const auto          r1{m.add<docs::text>("hello ")};
    const auto          r2{m.add<docs::text>("world")};
    m.add_root(r1);
    m.add_root(r2);

    std::ostringstream os;
    syntax::layout_engine{m}.render(os);
    CHECK(os.str() == "hello world");
}

namespace {

// `words` joined by breakable spaces in a fill, with no heads
[[nodiscard]] auto word_fill(syntax::doc_manager& m, std::initializer_list<std::string_view> words)
    -> syntax::doc_id {
    std::vector<syntax::doc_id> parts;
    for (const auto word : words) {
        if (!parts.empty()) { parts.emplace_back(m.line()); }
        parts.emplace_back(m.text(word));
    }
    return m.group(
        m.fill(std::move(parts), std::vector<stdx::option<syntax::doc_id>>(words.size() - 1)));
}

} // namespace

TEST_CASE("layout_engine fill keeps as many contents on a line as fit") {
    syntax::doc_manager m;
    const auto          root{word_fill(m, {"aaaa", "bbbb", "cccc", "dddd", "eeee"})};
    CHECK(helpers::render_docs(m, root, 100) == "aaaa bbbb cccc dddd eeee");
    CHECK(helpers::render_docs(m, root, 20) == "aaaa bbbb cccc dddd\n    eeee");
    CHECK(helpers::render_docs(m, root, 10) == "aaaa bbbb\n    cccc\n    dddd\n    eeee");
}

TEST_CASE("layout_engine fill fits its last content with what follows") {
    syntax::doc_manager m;
    const auto          root{m.concat({word_fill(m, {"aaaa", "bbbb"}), m.text(");")})};
    CHECK(helpers::render_docs(m, root, 11) == "aaaa bbbb);");
    CHECK(helpers::render_docs(m, root, 10) == "aaaa\n    bbbb);");
}

TEST_CASE("layout_engine assigned value stays, moves to the next line, or breaks inside") {
    syntax::doc_manager m;
    const auto          root{m.concat(
        {m.text("let x ="), m.assigned(word_fill(m, {"aaaa", "bbbb", "cccc"})), m.text(";")})};
    CHECK(helpers::render_docs(m, root, 23) == "let x = aaaa bbbb cccc;");
    CHECK(helpers::render_docs(m, root, 20) == "let x =\n    aaaa bbbb cccc;");
    CHECK(helpers::render_docs(m, root, 14) == "let x = aaaa\n    bbbb cccc;");
}

TEST_CASE("layout_engine hugs when the hugged doc's first line fits, else expands") {
    syntax::doc_manager m;
    const auto          make{[&](std::string_view head) {
        const auto inner{
            m.add<docs::group>(m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
                m.add<docs::text>("g("),
                m.add<docs::indent>(m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
                    m.add<docs::soft_line>(), m.add<docs::text>("argument_one, argument_two")))),
                m.add<docs::soft_line>(),
                m.add<docs::text>(")"))))};
        const auto hugged{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
            m.add<docs::text>(head), m.add<docs::text>("("), inner, m.add<docs::text>(")")))};
        const auto expanded{m.add<docs::concat>(helpers::make_vector<syntax::doc_id>(
            m.add<docs::text>(head),
            m.add<docs::text>("("),
            m.add<docs::indent>(m.add<docs::concat>(
                helpers::make_vector<syntax::doc_id>(m.add<docs::hard_line>(), inner))),
            m.add<docs::hard_line>(),
            m.add<docs::text>(")")))};
        return m.add<docs::group>(m.add<docs::hug>(hugged, expanded), true);
    }};

    CHECK(helpers::render_docs(m, make("f"), 20) == "f(g(\n    argument_one, argument_two\n))");
    CHECK(helpers::render_docs(m, make("a_long_function_name"), 20) ==
          "a_long_function_name(\n    g(\n        argument_one, argument_two\n    )\n)");
}

TEST_CASE("layout_engine hugs a head only when the head fits flat") {
    syntax::doc_manager m;
    // `f(` + a leading call that has a soft break + `, ` ahead of a broken literal `.{ ... })`
    const auto make{[&](std::string_view leading) {
        const auto lead{m.group(m.concat(
            helpers::make_vector<syntax::doc_id>(m.text("g("),
                                                 m.nest(m.concat({m.soft_line(), m.text(leading)})),
                                                 m.soft_line(),
                                                 m.text(")"))))};
        const auto literal{m.group(m.concat({m.text(".{"),
                                             m.nest(m.concat({m.line(), m.text(".a = 1,")})),
                                             m.line(),
                                             m.text("}")}),
                                   true)};
        const auto head{m.concat({m.text("f("), lead, m.text(", ")})};
        const auto hugged{m.concat({literal, m.text(")")})};
        const auto expanded{m.concat(helpers::make_vector<syntax::doc_id>(
            m.text("f("),
            m.nest(m.concat(helpers::make_vector<syntax::doc_id>(
                m.hard_line(), lead, m.text(","), m.hard_line(), literal, m.text(",")))),
            m.hard_line(),
            m.text(")")))};
        return m.hug(head, hugged, expanded);
    }};

    CHECK(helpers::render_docs(m, make("x"), 20) == "f(g(x), .{\n    .a = 1,\n})");
    // Measured with its soft break taken, the head would seem to fit: flat, it doesn't
    CHECK(helpers::render_docs(m, make("argument_one"), 20) ==
          "f(\n    g(argument_one),\n    .{\n        .a = 1,\n    },\n)");
}

} // namespace ghoti::tests
