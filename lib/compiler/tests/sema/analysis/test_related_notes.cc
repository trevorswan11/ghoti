#include <algorithm>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// The first `code` error `source` reports, which must point elsewhere through one located note
// whose text is `text` and which starts on zero-based line `line`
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

} // namespace ghoti::tests
