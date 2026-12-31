#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"
#include "support/diagnostic.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

const std::vector<helpers::mock_file> LIB{
    {"lib.gh", R"(
        import "inner.gh" as inner_;
        pub const inner = inner_;
        pub const Item = struct { pub v: i32 };
        pub const SIZE = 4;
        pub const twice = fn(n: i32): i32 { return n * 2; };
        pub const Pair = struct { pub a: i32, pub b: i32 };
        pub const PAIR: Pair = .{ .a = 5, .b = 6 };
        pub let mut count: i32 = 1;
        const hidden = 3;
    )"},
    {"inner.gh", R"(
        pub const DEPTH = 7;
        pub const Mode = enum { on, off };
    )"},
};

[[nodiscard]] auto run(std::string_view body) -> u32 {
    return helpers::compile_and_run(fmt::format("import \"lib.gh\" as lib; {}", body), LIB);
}

[[nodiscard]] auto errors(std::string_view body) -> std::vector<sema::error> {
    return helpers::resolver_error_codes(fmt::format("import \"lib.gh\" as lib; {}", body), LIB);
}

} // namespace

TEST_CASE("A destructuring takes names out of a module (#1734)") {
    const std::string_view names{GENERATE(
        "const .{ .|Item|, .|SIZE|, .|twice|, .inner = .{ .|DEPTH|, .Mode = |M| }, .PAIR = .{ "
        ".|a|, .b = _ } } = lib;",
        "const alias = lib; const .{ .|Item|, .|SIZE|, .|twice|, .|inner|, .|PAIR| } = alias;"
        "const .{ .|DEPTH|, .Mode = |M| } = inner; const .{ .|a|, .|b| } = PAIR; const _b = b;")};
    const std::string_view main{
        "pub const main = fn(): i32 { let m: M = .off; let it: Item = .{ .v = twice(SIZE) };"
        "return it.v * 10 + DEPTH + a + @intFromBool(i32, m == .off); };"};
    CAPTURE(names);
    CHECK(run(fmt::format("{} {}", names, main)) == 93);
}

TEST_CASE("A destructuring in a function takes names out of a module too") {
    const std::string_view how{GENERATE("const", "let")};
    CAPTURE(how);
    CHECK(run(fmt::format(R"(
        pub const main = fn(): i32 {{
            const h = lib;
            {} .{{ .|SIZE|, .|twice|, .inner = .{{ .|DEPTH| }} }} = h;
            return twice(SIZE) + DEPTH;
        }};
    )",
                          how)) == 15);
    // A `let mut` of the module's changes at run time, which a `const` can't, as with `lib.count`
    CHECK(run("pub const main = fn(): i32 { let .{ .count = |&mut c| } = lib; c += 4; return "
              "lib.count; };") == 5);
    CHECK(errors("const .{ .|count| } = lib; pub const main = fn(): i32 { return count; };") ==
          errors("const count = lib.count; pub const main = fn(): i32 { return count; };"));
}

TEST_CASE("A destructuring takes the members of a type") {
    CHECK(run(R"(
        const Limits = struct { pub const Item = u8; pub const MAX = 4; pub const next = fn(n: i32): i32 { return n + 1; }; };
        const Color = enum { red, green, pub const FIRST = @This().red; };
        const Tag = union(enum) { a: i32, b: void, pub const ZERO: @This() = .{ .a = 0 }; };
        const Box = fn(comptime T: type): type { return struct { pub const Held = T; pub const N = @sizeOf(T); }; };
        const .{ .|Item|, .|MAX|, .|next| } = Limits;
        const .{ .|green|, .|FIRST| } = Color;
        const .{ .|ZERO| } = Tag;
        const .{ .|Held|, .|N| } = Box(u32);
        const size = fn(comptime T: type): usize { const .{ .N = |n| } = Box(T); return n; };
        pub const main = fn(): i32 {
            let x: Item = MAX;
            let y: Held = 2;
            let zero = match (ZERO) { .a(|n|) => n, .b => 9 };
            return next(x) + @intCast(i32, y) + @intCast(i32, N + size(u16)) +
                @intFromBool(i32, green != FIRST) * 100 + zero;
        };
    )") == 113);
}

TEST_CASE("What follows names taken in a function is dropped and checked as ever") {
    constexpr std::string_view held{R"(
        let mut dropped: i32 = 0;
        const Held = struct { v: i32 };
        impl builtin.Drop for Held { pub const drop = fn(&mut self): void { dropped += self.v; }; }
        const L = struct { pub const N = 1; pub const Inner = struct { pub const M = 2; }; };
    )"};
    const std::string_view     names{GENERATE("const .{ .|SIZE| } = lib;",
                                              "const .{ .inner = .{ .|DEPTH| } } = lib;",
                                              "const .{ .|N|, .Inner = .{ .|M| } } = L;",
                                              "")};
    CAPTURE(names);
    CHECK(run(fmt::format("{} const work = fn(): void {{ let first = Held{{ .v = 1 }}; {}"
                          "let last = Held{{ .v = 20 }}; }};"
                          "pub const main = fn(): i32 {{ work(); return dropped; }};",
                          held,
                          names)) == 21);
    const auto twice{[&](std::string_view first) {
        return errors(fmt::format("{} const eat = fn(h: Held): void {{}};"
                                  "pub const main = fn(): i32 {{ {} let h = Held{{ .v = 1 }};"
                                  "eat(move h); eat(move h); return 0; }};",
                                  held,
                                  first));
    }};
    CHECK_FALSE(twice("").empty());
    CHECK(twice(names) == twice(""));
}

TEST_CASE("A `let` in a function takes values out of a type") {
    CHECK(run(R"(
        const L = struct { pub const N = 3; pub const T = u8; };
        const of = fn(comptime U: type): i32 { let .{ .|N| } = U; return N; };
        pub const main = fn(): i32 {
            let .{ .|N| } = L;
            let mut .{ .N = |m| } = L;
            m += of(L);
            return N * 10 + m;
        };
    )") == 36);
    // A type written for it is held to, though a type has none that fits
    CHECK_FALSE(errors("const L = struct { pub const N = 3; };"
                       "pub const main = fn(): i32 { let .{ .|N| }: i32 = L; return N; };")
                    .empty());
    CHECK(errors("const L = struct { pub const T = u8; };"
                 "pub const main = fn(): i32 { let .{ .|T| } = L; let x: T = 1; return x; };")
              .front() == sema::error::MUTABLE_TYPE_BINDING);
}

TEST_CASE("Only what a destructuring names is looked at, as with `m.X`") {
    const std::vector<helpers::mock_file> broken{
        {"bad.gh",
         "pub const fine = 1; pub const broken: i32 = \"no\"; pub const T = struct { x: Nope };"}};
    const auto codes{[&](std::string_view names) {
        return helpers::resolver_error_codes(
            fmt::format(
                "import \"bad.gh\" as bad; {} pub const main = fn(): i32 {{ return fine; }};",
                names),
            broken);
    }};
    CHECK(codes("const .{ .|fine| } = bad;") == codes("const fine = bad.fine;"));
}

TEST_CASE("A name a destructuring can't take is reported once, as it is for `m.X`") {
    const auto [pattern, code]{GENERATE(table<std::string_view, sema::error>({
        {".{ .|nope| }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ .nope = _ }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ .inner = .{ .|nope| } }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ .nope = .{ .|x|, .|y| } }", sema::error::UNDECLARED_IDENTIFIER},
        {".{ .hidden = .{ .|x| } }", sema::error::ILLEGAL_PRIVATE_ACCESS},
        {".{ .|hidden| }", sema::error::ILLEGAL_PRIVATE_ACCESS},
        {".{ |Item| }", sema::error::ILLEGAL_MATCH_PATTERN},
        {".{ .SIZE = 4 }", sema::error::ILLEGAL_MATCH_PATTERN},
        {".{ .Item = .on }", sema::error::ILLEGAL_MATCH_PATTERN},
        {".{ .SIZE = |a|, .SIZE = |b| }", sema::error::DUPLICATE_FIELD},
        {".{ .PAIR = .{ .a = 5 } }", sema::error::ILLEGAL_MATCH_PATTERN},
    }))};
    CAPTURE(pattern);
    const auto found{errors(
        fmt::format("const {} = lib; pub const main = fn(): i32 {{ return 0; }};", pattern))};
    CHECK(std::ranges::count(found, code) == 1);
    CHECK(found.size() == 1);
}

TEST_CASE("A name a destructuring can't take is underlined and nothing past it is") {
    const std::string  source{"const L = struct { pub const A = 1; };\n"
                              "const .{ .|nope| } = L;\n"
                              "pub const main = fn(): i32 { return 0; };\n"};
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, source);
    const auto found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {})};
    REQUIRE(found.errors.size() == 1);
    const auto span{UNWRAP(found.errors[0].to_formattable().span)};
    CHECK(span.start == source_location{1, 11});
    CHECK(span.end == source_location{1, 15});
}

TEST_CASE("A position says to use the name") {
    const auto found{
        helpers::type_check_diags("const L = struct { pub const A = 1; }; const .{ |A| } = L; pub "
                                  "const main = fn(): i32 { return A; };")};
    CHECK(found.message_contains("write `.|A|`"));
}

TEST_CASE("A function or a type in a function may name a module that the function named") {
    const std::string_view named{GENERATE("const ns = lib;",
                                          "let ns = lib;",
                                          "import \"lib.gh\" as ns;",
                                          "import \"lib.gh\" as ns; const .{ .|inner| } = ns;")};
    const std::string_view use{
        GENERATE("const f = fn(): i32 { return ns.twice(ns.SIZE) + ns.inner.DEPTH; }; return f();",
                 "const g = fn(): i32 { return fn(): i32 { return ns.twice(ns.SIZE); }() + 7; };"
                 "return g();",
                 "const S = struct { it: ns.Item, pub const get = fn(&self): i32 { return "
                 "self.it.v + ns.twice(ns.SIZE); }; };"
                 "let s = S{ .it = .{ .v = ns.inner.DEPTH } }; return s.get();",
                 "const add = fn(comptime T: type, x: T): i32 { return x + ns.SIZE + ns.SIZE; };"
                 "return add(u8, 7);")};
    CAPTURE(named, use);
    CHECK(run(fmt::format("pub const main = fn(): i32 {{ {} {} }};", named, use)) == 15);
}

TEST_CASE("A `match` a program writes still takes no module") {
    CHECK_FALSE(
        errors("pub const main = fn(): i32 { return match (lib) { .{ .|SIZE| } => SIZE }; };")
            .empty());
}

} // namespace ghoti::tests
