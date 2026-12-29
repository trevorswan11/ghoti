#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// An allocator whose `grow` and `fit` free what they are given only where they succeed
constexpr std::string_view PRELUDE{R"(
const Error = enum { out_of_memory };
const Option = builtin.Option;
const Result = builtin.Result;
@[allocator] const Alloc = struct<'r> {
    at: ^mut opaque,
    pub const alloc = fn(self, n: usize): Result([]mut u8, Error) { _ = self; _ = n; return .err(.out_of_memory); };
    pub const free = fn(self, @[releases] mem: []mut u8): void { _ = self; _ = mem; };
    pub const grow = fn(self, @[releases(.on_success)] mem: []mut u8, n: usize): Result([]mut u8, Error) {
        let new = self.alloc(n)?;
        self.free(mem);
        return .ok(new);
    };
    pub const fit = fn(self, @[releases(.on_success)] mem: []mut u8, n: usize): Option([]mut u8) {
        return self.grow(mem, n).ok_value();
    };
};
const see = fn(x: []u8): void { _ = x; };
)"};

[[nodiscard]] auto reported(std::string_view source) -> helpers::program_diagnostics {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    return helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {});
}

[[nodiscard]] auto raised(std::string_view source) -> std::vector<error> {
    std::vector<error> codes;
    const auto         found{reported(source)};
    for (const auto& at : found.errors) { codes.emplace_back(at.get_error()); }
    return codes;
}

[[nodiscard]] auto in_body(std::string_view body) -> std::vector<error> {
    return raised(fmt::format("pub const run = fn(a: Alloc): Result(void, Error) {{ let s = "
                              "a.alloc(4)?; {} return .ok; }};",
                              body));
}

auto outlived(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(in_body(body) == std::vector{error::BORROW_OUTLIVED});
}

auto accepted(std::string_view body) -> void {
    CAPTURE(body);
    CHECK(in_body(body).empty());
}

} // namespace

TEST_CASE("A call that succeeded has freed what it was given") {
    outlived("let n = a.grow(s, 9)?; see(s); a.free(n);");
    outlived("let n = a.grow(s, 9).unwrap(); see(s); a.free(n);");
    outlived("let part = s[1..]; let n = a.grow(s, 9)?; see(part); a.free(n);");
    outlived("if (a.fit(s, 2)) |n| { see(s); a.free(n); }");
    outlived("match (a.grow(s, 9)) { .ok(|n|) => { a.free(s); a.free(n); }, .err => {} }");
    outlived("let .some(|n|) = a.fit(s, 2) else { return .ok; }; see(s); a.free(n);");
    // Past a branch that saw it succeed, it may be gone
    outlived("if (a.fit(s, 2)) |n| { a.free(n); } see(s);");
}

TEST_CASE("A result that nothing has looked at leaves the memory unusable") {
    outlived("let r = a.fit(s, 2); see(s);");
    outlived("_ = a.fit(s, 0); a.free(s);");
    outlived("let r = a.fit(s, 2); if (r == .none or s[0] == 1) return .ok;");
    // Another call's failure says nothing of this one
    outlived("let t = a.alloc(4)?; let r = a.fit(s, 2); if (a.fit(t, 2) == .none) see(s);");
}

TEST_CASE("Memory is still the caller's where the call failed") {
    accepted("match (a.grow(s, 9)) { .ok(|n|) => a.free(n), .err => { see(s); a.free(s); } }");
    accepted("match (a.grow(s, 9)) { .err => a.free(s), .ok(|n|) => a.free(n) }");
    accepted("match (a.grow(s, 9)) { .ok(|n|) => a.free(n), _ => a.free(s) }");
    accepted("if (a.fit(s, 2)) |n| { a.free(n); } else { a.free(s); }");
    accepted("if (a.fit(s, 2)) |n| { a.free(n); return .ok; } see(s); a.free(s);");
    accepted("let .some(|n|) = a.fit(s, 2) else { a.free(s); return .ok; }; a.free(n);");
    accepted("let r = a.fit(s, 2); if (r == .none) { a.free(s); } else { a.free(r!); }");
    accepted("let r = a.fit(s, 2); if (r != .none) { a.free(r!); } else { a.free(s); }");
    accepted("let r = a.fit(s, 2); let failed = r.is_none(); if (failed) a.free(s);");
    accepted("let r = a.fit(s, 2); if (r == .none and s[0] == 1) a.free(s);");
    accepted("@assert(a.fit(s, 2) == .none); a.free(s);");
    // Trying again after a failure
    accepted("for (0..3) |_| { if (a.fit(s, 2)) |n| { a.free(n); return .ok; } } a.free(s);");
}

TEST_CASE("What a combinator gives says whether the call failed only where it follows from it") {
    accepted("let r = a.grow(s, 9).map(fn(n: []mut u8): usize { return n.len; }); "
             "if (r.is_err()) a.free(s);");
    accepted("let r = a.fit(s, 9).ok_or(true).map_err(fn(b: bool): u8 { _ = b; return 1; }); "
             "if (!r.is_ok()) a.free(s);");
    // A `.none` here may be the closure's
    outlived("let r = a.fit(s, 9).and_then(fn(n: []mut u8): Option(u8) { _ = n; return .none; }); "
             "if (r == .none) a.free(s);");
}

TEST_CASE("A result that something else wrote to says nothing") {
    outlived("let mut r = a.fit(s, 2); r = .none; if (r == .none) see(s);");
    outlived("let mut r = a.fit(s, 2); let p = &mut r; *p = .none; if (r == .none) see(s);");
    // An earlier turn's result says nothing of this one's
    outlived("let mut r: Option([]mut u8) = .none; for (0..3) |_| { let was = r; "
             "r = a.fit(s, 2); if (was == .none) see(s); }");
}

TEST_CASE("The new memory takes the old one's place") {
    accepted("let mut m = s; m = a.grow(m, 9)?; see(m); a.free(m);");
    accepted("let mut m = s; for (0..3) |_| { m = a.grow(m, 9)?; } see(m); a.free(m);");
    accepted("let mut m = s; if (a.fit(m, 9)) |n| { m = n; } see(m); a.free(m);");
    accepted("let mut m = s; while (a.fit(m, 9)) |n| { m = n; } a.free(m);");
    accepted("let n = if (a.fit(s, 2)) |x| x else s; see(n); a.free(n);");
    // Whichever of them it was, what named it is gone
    outlived("let mut m = s; for (0..3) |_| { m = a.grow(m, 9)?; } a.free(m); see(m);");
    outlived("let n = if (a.fit(s, 2)) |x| x else s; a.free(n); a.free(n);");
    accepted("let mut m = s; for (0..3) |_| { m = a.grow(m, 9)?; } a.free(m); m = a.alloc(1)?; "
             "see(m); a.free(m);");
    // The old name is still gone where it was freed
    outlived("let n = if (a.fit(s, 2)) |x| x else s; see(s); a.free(n);");
}

TEST_CASE("A function that frees only on success carries the mark to its callers") {
    CHECK(raised("const more = fn(a: Alloc, @[releases(.on_success)] m: []mut u8): Result([]mut "
                 "u8, Error) "
                 "{ if (m.len == 0) return .err(.out_of_memory); return .ok(a.grow(m, 9)?); }; "
                 "pub const run = fn(a: Alloc): Result(void, Error) { let s = a.alloc(4)?; "
                 "let n = more(a, s); if (n) |x| a.free(x) else |_| a.free(s); return .ok; };")
              .empty());
    CHECK(raised("const more = fn(a: Alloc, @[releases(.on_success)] m: []mut u8): Result([]mut "
                 "u8, Error) "
                 "{ return a.grow(m, 9); }; pub const run = fn(a: Alloc): Result(void, Error) { "
                 "let s = a.alloc(4)?; let n = more(a, s)?; see(s); a.free(n); return .ok; };") ==
          std::vector{error::BORROW_OUTLIVED});
    // One that fails after it freed breaks its promise
    CHECK(raised("pub const more = fn(a: Alloc, @[releases(.on_success)] m: []mut u8): "
                 "Result([]mut u8, Error) { a.free(m); return .ok(a.alloc(9)?); };") ==
          std::vector{error::BORROW_OUTLIVED});
    // What always frees may, and is told by a plain mark
    CHECK(
        raised("pub const more = fn(a: Alloc, @[releases] m: []mut u8): Result([]mut u8, Error) { "
               "a.free(m); return .ok(a.alloc(9)?); };")
            .empty());
}

TEST_CASE("A function that may free what it was given is asked for the mark") {
    const std::string source{
        "pub const more = fn(a: Alloc, m: []mut u8): Result([]mut u8, Error) { "
        "return a.grow(m, 9); };"};
    const auto found{reported(source)};
    REQUIRE(found.errors.size() == 1);
    const auto& asked{*found.errors.begin()};
    CHECK(asked.get_error() == error::UNMARKED_INVALIDATES);
    REQUIRE(asked.get_fixes().size() == 1);
    REQUIRE(asked.get_fixes()[0].edits.size() == 1);
    CHECK(asked.get_fixes()[0].edits[0].replacement == "@[releases(.on_success)] ");

    // One whose result can't say it failed frees it as far as its callers know
    const auto plain{reported("pub const more = fn(a: Alloc, m: []mut u8): void { "
                              "_ = a.grow(m, 9); };")};
    REQUIRE(plain.errors.size() == 1);
    REQUIRE(plain.errors.begin()->get_fixes().size() == 1);
    CHECK(plain.errors.begin()->get_fixes()[0].edits[0].replacement == "@[releases] ");
}

TEST_CASE("What a value holds may be freed on success as well") {
    constexpr std::string_view BUFFER{
        "const Buffer = struct<'r> { a: Alloc<'r>, m: []'r mut u8 }; "
        "const more = fn(b: &mut Buffer): Result(void, Error) { b.m = b.a.grow(b.m, 9)?; return "
        ".ok; }; "
        "pub const run = fn(a: Alloc): Result(void, Error) { let s = a.alloc(4)?; "
        "let mut b = Buffer{ .a = a, .m = s }; "};
    CHECK(raised(fmt::format("{}more(&mut b)?; see(s); return .ok; }};", BUFFER)) ==
          std::vector{error::BORROW_OUTLIVED});
    CHECK(raised(fmt::format("{}if (more(&mut b).is_err()) see(s); return .ok; }};", BUFFER))
              .empty());
    // What it stored in its place is still there
    CHECK(raised(fmt::format("{}more(&mut b)?; see(b.m); a.free(b.m); return .ok; }};", BUFFER))
              .empty());
    CHECK(raised(fmt::format("{}more(&mut b)?; a.free(b.m); see(b.m); return .ok; }};", BUFFER)) ==
          std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("What a call freed is replaced only where every way out of it stored something else") {
    const auto run{[](std::string_view more, std::string_view then) {
        CAPTURE(more, then);
        return raised(
            fmt::format("const Buffer = struct<'r> {{ a: Alloc<'r>, m: []'r mut u8 }}; "
                        "const more = fn(b: &mut Buffer, c: bool): Result(void, Error) "
                        "{{ {} return .ok; }}; pub const run = fn(a: Alloc): Result(void, "
                        "Error) {{ let s = a.alloc(4)?; let mut b = Buffer{{ .a = a, .m = "
                        "s }}; more(&mut b, false)?; {} return .ok; }};",
                        more,
                        then));
    }};
    const auto gone{std::vector{error::BORROW_OUTLIVED}};
    CHECK(run("b.a.free(b.m); if (c) b.m = b.a.alloc(1)?;", "see(b.m);") == gone);
    CHECK(run("if (c) { b.a.free(b.m); b.m = b.a.alloc(1)?; }", "see(s);") == gone);
    CHECK(run("let n = b.a.alloc(1)?; b.a.free(b.m); b.m = n; _ = c;", "see(b.m);").empty());
    CHECK(run("if (c) { let n = b.a.alloc(1)?; b.a.free(b.m); b.m = n; }", "see(b.m);").empty());
}

TEST_CASE("An impl frees no more than its interface says") {
    constexpr std::string_view PROGRAM{
        "const Grows = interface {{ const more = fn(&mut self, {} m: []mut u8): Option([]mut u8); "
        "}}; "
        "const G = struct<'r> {{ a: Alloc<'r> }}; impl Grows for G {{ "
        "pub const more = fn(&mut self, {} m: []mut u8): Option([]mut u8) {{ {} }}; }}"};
    const auto check{[&](std::string_view asked, std::string_view given, std::string_view body) {
        CAPTURE(asked, given);
        return raised(fmt::format(PROGRAM, asked, given, body));
    }};
    const auto on_success{"@[releases(.on_success)]"};
    const auto always{"@[releases]"};
    const auto fits{"return self.a.fit(m, 9);"};
    const auto frees{"self.a.free(m); return .none;"};
    const auto wrong{std::vector{error::UNMARKED_INVALIDATES}};
    CHECK(check(on_success, on_success, fits).empty());
    CHECK(check(always, on_success, fits).empty());
    CHECK(check(on_success, always, frees) == wrong);
    CHECK(check("", on_success, fits) == wrong);

    // A call through either goes by what the interface says
    const auto called{[&](std::string_view by) {
        return raised(
            fmt::format(PROGRAM, on_success, on_success, fits) +
            fmt::format(" pub const run = fn(g: &mut {}, a: Alloc): Result(void, Error) {{ "
                        "let s = a.alloc(4)?; if (g.more(s)) |n| a.free(n) else see(s); "
                        "let t = a.alloc(4)?; _ = g.more(t); see(t); return .ok; }};",
                        by));
    }};
    CHECK(called("dyn Grows") == std::vector{error::BORROW_OUTLIVED});
    CHECK(raised(fmt::format(PROGRAM, on_success, on_success, fits) +
                 " const go = fn(g: &mut impl Grows, a: Alloc): Result(void, Error) { "
                 "let s = a.alloc(4)?; if (g.more(s)) |n| a.free(n) else see(s); "
                 "let t = a.alloc(4)?; _ = g.more(t); see(t); return .ok; }; "
                 "pub const run = fn(a: Alloc): void { let mut g = G{ .a = a }; "
                 "_ = go(&mut g, a); };") == std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("A future frees what it was given once it is awaited") {
    constexpr std::string_view PROGRAM{
        "const more = async fn(a: Alloc, @[releases(.on_success)] m: []mut u8): Option([]mut u8) "
        "{{ "
        "return a.fit(m, 9); }}; pub const run = async fn(a: Alloc): Result(void, Error) {{ "
        "let s = a.alloc(4)?; {} return .ok; }};"};
    CHECK(raised(fmt::format(PROGRAM, "if (more(a, s).await) |n| a.free(n) else a.free(s);"))
              .empty());
    CHECK(raised(fmt::format(PROGRAM, "let n = more(a, s).await; see(s);")) ==
          std::vector{error::BORROW_OUTLIVED});
}

TEST_CASE("`.on_success` goes on a slice, where the result can say that it failed") {
    const auto illegal{std::vector{error::ILLEGAL_ATTRIBUTE}};
    CHECK(raised("pub const f = fn(@[releases(.on_success)] m: []mut u8): void { _ = m; };") ==
          illegal);
    CHECK(raised("pub const f = fn(@[releases(.on_success)] m: []mut u8): bool { _ = m; "
                 "return true; };") == illegal);
    CHECK(raised("pub const f = fn(@[releases(.on_success)] m: &mut u8): Option(u8) { _ = m; "
                 "return .none; };") == illegal);
    CHECK(raised("pub const f = fn(@[releases(.never)] m: []mut u8): Option(u8) { _ = m; "
                 "return .none; };") == illegal);
    CHECK(raised("pub const T = struct { x: u8, @[releases(.on_success)] pub const f = "
                 "fn(&mut self): Option(u8) { return .some(self.x); }; };") == illegal);
    // Whatever the parameter's type is written as
    CHECK(raised("const S = []mut u8; pub const f = fn(@[releases(.never)] m: S): Option(u8) { "
                 "_ = m; return .none; };") == illegal);
    // An interface's own signature, which has no body
    CHECK(raised("pub const I = interface { const f = fn(&mut self, @[releases(.on_success)] "
                 "m: &mut u8): Option(u8); };") == illegal);
    CHECK(raised(
              "const I = interface { const f = fn(&mut self, @[releases(.on_success)] "
              "m: []mut u8): bool; }; const T = struct { x: u8 }; impl I for T { "
              "pub const f = fn(&mut self, m: []mut u8): bool { _ = m; return self.x == 0; }; }") ==
          illegal);
    // An alias of either is one
    CHECK(
        raised("const Maybe = Option(u8); pub const f = fn(@[releases(.on_success)] m: []mut u8): "
               "Maybe { _ = m; return .none; };")
            .empty());
}

} // namespace ghoti::tests
