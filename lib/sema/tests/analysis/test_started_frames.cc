#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"
#include "support/test.hh"

// Moving a generator or a future after it started, which would leave its borrows of itself behind
namespace ghoti::tests {

namespace {

constexpr std::string_view WALKS{R"(
const walks = gen fn(n: i32): i32 { for (0..3) |x| { yield n + x; } };
const Walk = @TypeOf(walks(1));
const step = fn(g: &mut auto): void { _ = g.next(); };
const look = fn(g: &mut auto): void { _ = g; };
const Held = struct {
    g: Walk,
    n: i32,
    pub const count = fn(&mut self): void { self.n += 1; };
    pub const run = fn(&mut self): void { self.count(); _ = self.g.next(); };
};
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format("{}\npub const main = fn(): i32 {{ {} }};\n", WALKS, body);
}

} // namespace

TEST_CASE("A generator that started is moved by nothing") {
    const std::string_view moved{
        GENERATE("let mut h = move g; return h.next()!;",
                 "for (move g) |x| { return x; } return 0;",
                 "let mut l = .{ .g = move g }; return l.g.next()!;",
                 "let f = fn(): i32 |move g| { _ = &g; return 1; }; return f();",
                 "step(&mut g); let mut h = move g; return h.next()!;")};
    CAPTURE(moved);
    CHECK(helpers::raised(program(fmt::format("let mut g = walks(1); _ = g.next(); {}", moved)),
                          sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("Each way to start one counts") {
    const std::string_view started{GENERATE("_ = g.next();",
                                            "step(&mut g);",
                                            "for (&mut g) |_| { break; }",
                                            "let p = &mut g; _ = p.next();",
                                            "let mut k: i32 = 1; if (k == 1) { step(&mut g); }",
                                            "let mut i: i32 = 0; while (i < 2) : (i += 1) { if (i "
                                            "== 1) { let h = move g; _ = h; return 0; } "
                                            "_ = g.next(); }")};
    CAPTURE(started);
    CHECK(helpers::raised(
        program(
            fmt::format("let mut g = walks(1); {} let mut h = move g; return h.next()!;", started)),
        sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("One held in a struct starts with the method that runs it") {
    constexpr std::string_view CALL{"let mut h: Held = .{{ .g = walks(1), .n = 0 }}; h.{}(); let "
                                    "mut k = move h; return k.g.next()!;"};
    CHECK(helpers::raised(program(fmt::format(CALL, "run")), sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::compile_and_run(program(fmt::format(CALL, "count"))) == 1);
}

TEST_CASE("One that can't have started is moved as before") {
    CHECK(helpers::compile_and_run(
              program("let mut g = walks(1); let mut h = move g; return h.next()!;")) == 1);
    CHECK(helpers::compile_and_run(program(
              "let mut g = walks(1); look(&mut g); let mut h = move g; return h.next()!;")) == 1);
    // Another one in its place hasn't started
    CHECK(helpers::compile_and_run(program("let mut g = walks(1); _ = g.next(); g = walks(5);"
                                           "let mut h = move g; return h.next()!;")) == 5);
    // Nor has the one each turn of a loop makes
    CHECK(
        helpers::compile_and_run(program(
            "let mut s: i32 = 0; let mut i: i32 = 0;"
            "while (i < 3) : (i += 1) { let mut g = walks(i); let mut h = move g; s += h.next()!; }"
            "return s;")) == 3);
}

TEST_CASE("One that has finished may be given to what only lets go of it") {
    CHECK(helpers::compile_and_run(program("let mut g = walks(1); let mut s: i32 = 0;"
                                           "for (&mut g) |x| { s += x; }"
                                           "builtin.mem_forget(move g); return s;")) == 6);
    // Also through a function that does nothing else with it
    CHECK(helpers::compile_and_run(R"(
const walks = gen fn(n: i32): i32 { for (0..3) |x| { yield n + x; } };
const done = fn(g: auto): void { builtin.mem_forget(move g); };
pub const main = fn(): i32 { let mut g = walks(1); step(&mut g); done(move g); return 4; };
const step = fn(g: &mut auto): void { _ = g.next(); };
)") == 4);
}

TEST_CASE("The error says where it started and what to do") {
    const auto found{helpers::analysis_diagnostics(
        program("let mut g = walks(1); _ = g.next(); let mut h = move g; return h.next()!;"))};
    REQUIRE(found.errors.size() == 1);
    CHECK(UNWRAP(found.errors[0].get_message())
              .starts_with("`g` is moved after the generator it holds may have started"));
    REQUIRE(found.errors[0].get_notes().size() == 1);
    CHECK(found.errors[0].get_notes().front().text == "the generator may start here");
}

TEST_CASE("A future that was polled stays too") {
    CHECK(helpers::raised(R"(
const work = async fn(): i32 { return 3; };
const poll_once = fn(f: &mut auto, cx: &mut builtin.Context): void { _ = f.poll(cx); };
const go = fn(cx: &mut builtin.Context): void {
    let mut f = work();
    poll_once(&mut f, cx);
    let g = move f;
    _ = g;
};
pub const main = fn(): i32 { _ = &go; return 0; };
)",
                          sema::error::STARTED_FRAME_MOVED));
}

} // namespace ghoti::tests
