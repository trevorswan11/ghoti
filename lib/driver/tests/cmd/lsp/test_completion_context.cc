#include <algorithm>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "support/diagnostic.hh"

namespace ghoti::tests {

namespace {

using lsp::completion_place;

// The context at the end of `text`
[[nodiscard]] auto at_end(std::string_view text) -> lsp::completion_context {
    const auto line{static_cast<usize>(std::ranges::count(text, '\n'))};
    const auto last{text.rfind('\n')};
    const auto column{last == std::string_view::npos ? text.size() : text.size() - last - 1};
    return lsp::completion_context_at(text, {line, column});
}

} // namespace

TEST_CASE("a completion context is nowhere inside a comment, a string, a character or a number") {
    CHECK(at_end("// a sentence.").place == completion_place::NOWHERE);
    CHECK(at_end("/// A doc comment. It goes on").place == completion_place::NOWHERE);
    CHECK(at_end("const a = 1; // note.").place == completion_place::NOWHERE);
    CHECK(at_end("const s = \"a.").place == completion_place::NOWHERE);
    CHECK(at_end("const s = \"x@y").place == completion_place::NOWHERE);
    CHECK(at_end("const c = 'a").place == completion_place::NOWHERE);
    CHECK(at_end("const f = fn(x: &'a").place == completion_place::NOWHERE);
    CHECK(at_end("const n = 12").place == completion_place::NOWHERE);
    CHECK(at_end("const n = 1.").place == completion_place::NOWHERE);
    CHECK(at_end("const n = 0x1f").place == completion_place::NOWHERE);

    // Inside a closed string, but not after it
    CHECK(lsp::completion_context_at("f(\"a.b\", x)", {0, 5}).place == completion_place::NOWHERE);
    CHECK(at_end("const s = \"a.\"; le").place == completion_place::NAME);

    // A comment on an earlier line doesn't reach the next one
    CHECK(lsp::completion_context_at("// one.\nconst a = b", {1, 11}).place ==
          completion_place::NAME);
}

TEST_CASE("a completion context finds a builtin being typed and what it replaces") {
    const auto bare{at_end("const n = @")};
    CHECK(bare.place == completion_place::BUILTIN);
    CHECK(bare.word.empty());
    CHECK(bare.replaced == source_span{{0, 10}, {0, 11}});

    const auto partial{at_end("    return @intC")};
    CHECK(partial.place == completion_place::BUILTIN);
    CHECK(partial.word == "intC");
    CHECK(partial.replaced == source_span{{0, 11}, {0, 16}});

    // The cursor in the middle of a name replaces what's before it
    const auto middle{lsp::completion_context_at("const n = @sizeOf(u8);", {0, 14})};
    CHECK(middle.place == completion_place::BUILTIN);
    CHECK(middle.word == "siz");
}

TEST_CASE("a completion context tells a receiver's member from an implicit access") {
    CHECK(at_end("let a = b.").place == completion_place::MEMBER);
    CHECK(at_end("let a = b.fie").place == completion_place::MEMBER);
    CHECK(at_end("let a = self.").place == completion_place::MEMBER);
    CHECK(at_end("let a = f(x).").place == completion_place::MEMBER);
    CHECK(at_end("let a = xs[0].").place == completion_place::MEMBER);
    CHECK(at_end("let a = opt?.").place == completion_place::MEMBER);
    CHECK(at_end("let a = b.fie").word == "fie");

    CHECK(at_end("let c: Color = .").place == completion_place::IMPLICIT);
    CHECK(at_end("let c: Color = .re").place == completion_place::IMPLICIT);
    CHECK(at_end("f(a, .").place == completion_place::IMPLICIT);
    CHECK(at_end("return .").place == completion_place::IMPLICIT);
    CHECK(at_end("match (v) { .").place == completion_place::IMPLICIT);
}

TEST_CASE("a completion context finds the type an initializer's entry is for") {
    const auto first{at_end("let b = Box{ .")};
    CHECK(first.place == completion_place::FIELD_NAME);
    CHECK(first.initialized == std::vector<std::string_view>{"Box"});
    CHECK(first.written.empty());

    // Through a path, after entries whose values hold brackets of their own
    const auto later{at_end("let p = util.Point{ .x = f(1, 2), .inner = .{ .a = 1 }, .y")};
    CHECK(later.place == completion_place::FIELD_NAME);
    CHECK(later.initialized == std::vector<std::string_view>{"util", "Point"});
    CHECK(later.written == std::vector<std::string_view>{"x", "inner"});
    CHECK(later.word == "y");

    // A value's `.`, a function's body and a match's arms aren't entries
    CHECK(at_end("let b = Box{ .w = .").place == completion_place::IMPLICIT);
    CHECK(at_end("const f = fn(): Box { .").place == completion_place::IMPLICIT);
    CHECK(at_end("match (v) { .").place == completion_place::IMPLICIT);
}

TEST_CASE("a completion context tells a type from a statement's start from an expression") {
    CHECK(at_end("let a: ").place == completion_place::TYPE);
    CHECK(at_end("let a: us").place == completion_place::TYPE);
    CHECK(at_end("const f = fn(a: i32, b: ^mut ").place == completion_place::TYPE);
    CHECK(at_end("const f = fn(a: []").place == completion_place::TYPE);
    CHECK(at_end("const f = fn<'a>(a: &'a ").place == completion_place::TYPE);
    CHECK(at_end("const f = fn<'a>(a: []'a u").place == completion_place::TYPE);
    CHECK(at_end("const f = fn(a: [4]&").place == completion_place::TYPE);
    CHECK(at_end("const f = fn(): ").place == completion_place::TYPE);
    CHECK(at_end("let a: i32 = ").place == completion_place::NAME);

    CHECK(at_end("").top_level);
    CHECK(at_end("").statement_start);
    CHECK(at_end("const a = 1;\nco").statement_start);
    CHECK(at_end("const a = 1;\nco").top_level);

    const auto body{at_end("const f = fn(): i32 {\n    let a = 1;\n    re")};
    CHECK(body.statement_start);
    CHECK_FALSE(body.top_level);
    const auto inner{at_end("const f = fn(): i32 {\n    let a = 1 + ")};
    CHECK_FALSE(inner.statement_start);
    CHECK_FALSE(inner.top_level);
}

TEST_CASE("a completion context finds an import's path and its library name") {
    const auto bare{at_end("import \"")};
    CHECK(bare.place == completion_place::IMPORT_PATH);
    CHECK(bare.import_folder.empty());
    CHECK(bare.word.empty());

    const auto nested{at_end("import \"shapes/inner/bo")};
    CHECK(nested.place == completion_place::IMPORT_PATH);
    CHECK(nested.import_folder == "shapes/inner/");
    CHECK(nested.word == "bo");
    CHECK(nested.replaced == source_span{{0, 21}, {0, 23}});

    // Inside a closed string too, and in no other string
    CHECK(lsp::completion_context_at("import \"ut\" as u;", {0, 10}).place ==
          completion_place::IMPORT_PATH);
    CHECK(at_end("const s = \"ut").place == completion_place::NOWHERE);

    CHECK(at_end("import ").import_name);
    CHECK(at_end("import st").import_name);
    CHECK_FALSE(at_end("const a = st").import_name);
}

TEST_CASE("a completion context is a name anywhere else") {
    const auto name{at_end("let a = de")};
    CHECK(name.place == completion_place::NAME);
    CHECK(name.word == "de");
    CHECK(name.replaced == source_span{{0, 8}, {0, 10}});

    CHECK(at_end("").place == completion_place::NAME);
    CHECK(at_end("let a = ").place == completion_place::NAME);
    CHECK(at_end("for (0..").place == completion_place::NAME);
    CHECK(at_end("@[inl").place == completion_place::NAME);
}

} // namespace ghoti::tests
