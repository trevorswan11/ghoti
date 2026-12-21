#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/module/fingerprint.hh"
#include "compiler/module/parse_cache.hh"
#include "support/diagnostic.hh"
#include "support/source_file.hh"

namespace ghoti::tests {

namespace {

constexpr std::string_view MODULE{R"(
import std;

pub const Shape = interface {
    pub const area = fn(&self): i32;
    pub const doubled = fn(&self): i32 { return self.area() * 2; };
};

@[derive(std.cmp.Equatable)]
pub const Square = struct {
    pub side: i32,
    pub const scaled = fn(&self, by: i32): i32 { return self.side * by; };
};

impl Shape for Square {
    pub const area = fn(&self): i32 { return self.side * self.side; };
}

impl(T: type) Shape for std.ArrayList(T) {
    pub const area = fn(&self): i32 { return 0; };
}

pub const limit = fn(): i32 { return 28; };
pub const first = fn(comptime T: type, items: []T): T { return items[0]; };
pub const twice = fn(x: auto): @TypeOf(x) { return x + x; };
pub const Pair = fn(T: type): type { return struct { a: T, b: T }; };
pub const table: [4]u8 = .{ 1, 2, 3, 4 };

test "limit" { @expect(limit() == 28); }
)"};

[[nodiscard]] auto prints_of(std::string_view text, const mod::comptime_read_set& read = {})
    -> mod::fingerprints {
    const source_file source{std::string{text}};
    ghoti::arena      arena;
    ast::AST          ast;
    const auto        diagnostics{mod::parse_source(source, ast, arena)};
    INFO(fmt::format("{}", diagnostics));
    REQUIRE(diagnostics.empty());
    return mod::fingerprint(source, ast, read);
}

[[nodiscard]] auto replaced(std::string_view from, std::string_view to) -> std::string {
    const auto at{MODULE.find(from)};
    REQUIRE(at != std::string_view::npos);
    std::string out{MODULE};
    out.replace(at, from.size(), to);
    return out;
}

struct edit {
    std::string_view from;
    std::string_view to;
};

} // namespace

TEST_CASE("An edit inside a plain function's body or a test keeps both fingerprints") {
    const auto change{GENERATE(edit{"return 28;", "let n: i32 = 14; return n * 2;"},
                               edit{"return self.side * by;", "return by * self.side;"},
                               edit{"{ return self.side * self.side; }", "{ return 1; }"},
                               edit{"@expect(limit() == 28);", "@expect(limit() != 0);"},
                               edit{"pub const limit", "// A comment\n  pub  const   limit"})};
    CHECK(prints_of(replaced(change.from, change.to)) == prints_of(MODULE));
}

TEST_CASE("An edit importers can see changes the interface fingerprint alone") {
    const auto change{GENERATE(edit{"limit = fn(): i32", "limit = fn(): i64"},
                               edit{"by: i32", "by: i64"},
                               edit{"pub side: i32", "pub side: i32, pub tag: u8"},
                               edit{"pub const limit", "const limit"},
                               edit{".{ 1, 2, 3, 4 }", ".{ 1, 2, 3, 5 }"},
                               // Bodies a caller instantiates or that decide a type
                               edit{"return items[0];", "return items[1];"},
                               edit{"return x + x;", "return x * 2;"},
                               edit{"{ a: T, b: T }", "{ a: T, b: T, c: T }"},
                               edit{"return self.area() * 2;", "return self.area() + 1;"},
                               edit{"{ return 0; }", "{ return 1; }"})};
    const auto before{prints_of(MODULE)};
    const auto after{prints_of(replaced(change.from, change.to))};
    INFO(change.from);
    CHECK(after.interface != before.interface);
    CHECK(after.impls == before.impls);
}

TEST_CASE("An impl or derive header changes the impl fingerprint") {
    const auto change{
        GENERATE(edit{"impl Shape for Square", "impl Shape for i32"},
                 edit{"impl(T: type) Shape for std.ArrayList(T)", "impl Shape for bool"},
                 edit{"@[derive(std.cmp.Equatable)]", ""},
                 edit{"derive(std.cmp.Equatable)", "derive(std.hash.Hashable)"})};
    const auto before{prints_of(MODULE)};
    const auto after{prints_of(replaced(change.from, change.to))};
    INFO(change.from);
    CHECK(after.impls != before.impls);
    CHECK(after.interface != before.interface);
}

TEST_CASE("A body read at compile time is part of the interface") {
    const mod::comptime_read_set read{"limit"};
    const auto                   edited{replaced("return 28;", "return 29;")};
    CHECK(prints_of(edited) == prints_of(MODULE));
    CHECK(prints_of(edited, read).interface != prints_of(MODULE, read).interface);

    // Only the bodies named are read
    const auto other{replaced("return self.side * by;", "return by;")};
    CHECK(prints_of(other, read) == prints_of(MODULE, read));
}

TEST_CASE("A parse keeps its file's fingerprints") {
    mod::parse_cache cache;
    const auto       parsed{cache.get("module.gh", std::string{MODULE})};
    CHECK(parsed->prints == prints_of(MODULE));
}

TEST_CASE("Tokens lexed again around an edit are those of the whole text") {
    constexpr std::string_view TEXT{R"(const a = 1..=2; // one
const text =
    \\first
    \\second
;
const b = a >>= 3;
/// documented
const c = "s" ++ 'c';
const @"raw" = @sizeOf(u8) + 0x1F + 1.5e3;
const d = t.0.1 + 2.5;
)"};
    const auto                 old{mod::lex_tokens(TEXT)};
    const auto                 written{GENERATE(as<std::string_view>{},
                                                "",
                                                " ",
                                                "\n",
                                                "x",
                                                "=",
                                                ".",
                                                "\"",
                                                "//",
                                                "\\\\",
                                                "    \\\\third\n",
                                                "const d = 4;\n")};
    const auto                 removed{GENERATE(0UZ, 1UZ, 2UZ, 7UZ)};

    // Every place the edit could be made
    for (usize at{0}; at + removed <= TEXT.size(); ++at) {
        std::string text{TEXT};
        text.replace(at, removed, written);
        INFO(text);
        REQUIRE(mod::relex_tokens(TEXT, old, text) == mod::lex_tokens(text));
    }
}

} // namespace ghoti::tests
