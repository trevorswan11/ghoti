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
                                            "let mut k: i32 = 1; if (k == 1) { step(&mut g); }")};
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

TEST_CASE("One that started is dropped where it is") {
    const auto found{helpers::analysis_diagnostics(
        program("let mut g = walks(1); _ = g.next(); builtin.drop(move g); return 0;"))};
    REQUIRE(found.errors.size() == 1);
    CHECK(UNWRAP(found.errors[0].get_message()).ends_with("drop it where it is with `_ = g`"));
    CHECK(helpers::compile_and_run(
              program("let mut g = walks(1); let v = g.next()!; _ = g; return v;")) == 1);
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

TEST_CASE("A move in a loop is after what an earlier turn started") {
    const auto found{helpers::analysis_diagnostics(program(
        "let mut g = walks(1); let mut i: i32 = 0;"
        "while (i < 2) : (i += 1) {"
        "if (i == 1) { let mut h = move g; return h.next()!; } _ = g.next(); } return 0;"))};
    REQUIRE(found.errors.size() == 1);
    CHECK(found.errors[0].get_error() == sema::error::STARTED_FRAME_MOVED);
}

TEST_CASE("One moves with whatever holds it") {
    // By a method that takes `self`, in an array, and in a union
    const std::string_view body{
        GENERATE("let mut h: Taken = .{ .g = walks(1) }; _ = h.g.next(); return h.take();",
                 "let mut gs = [_]Walk{ walks(1), walks(2) }; _ = gs[0].next(); let hs = move gs; "
                 "_ = hs; return 0;",
                 "let mut u: Either = .{ .g = walks(1) }; step(&mut u.g); let v = move u; _ = v; "
                 "return 0;")};
    CAPTURE(body);
    CHECK(helpers::raised(
        fmt::format(
            "{}\nconst Taken = struct {{ g: Walk, pub const take = fn(self): i32 {{ _ = self;"
            "return 1; }}; }};\nconst Either = union(enum) {{ g: Walk, none: void }};\n"
            "pub const main = fn(): i32 {{ {} }};\n",
            WALKS,
            body),
        sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("Only a value put in its very place makes one new") {
    // A loop that ends by itself has started `g` and put nothing in its place
    constexpr std::string_view IN_LOOP{
        "let mut g = walks(1); for (&mut g) |_| {{ g = walks(5); {} }} {}"
        "let mut h = move g; return h.next()!;"};
    CHECK(helpers::compile_and_run(program(fmt::format(IN_LOOP, "break;", "else { return 0; }"))) ==
          5);
    CHECK(helpers::raised(program(fmt::format(IN_LOOP, "break;", "")),
                          sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::raised(program(fmt::format(IN_LOOP, "", "")), sema::error::STARTED_FRAME_MOVED));

    constexpr std::string_view IN_ARRAY{
        "let mut gs = [_]Walk{{ walks(1), walks(2) }}; let mut i: usize = 0; _ = &mut i;"
        "_ = gs[0].next(); gs[{}] = walks(5); let mut hs = move gs; return hs[0].next()!;"};
    CHECK(helpers::compile_and_run(program(fmt::format(IN_ARRAY, "0"))) == 5);
    CHECK(helpers::raised(program(fmt::format(IN_ARRAY, "i")), sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("A borrow leads to what it holds by then, and is nothing itself") {
    const std::string_view body{GENERATE(
        // Neither making nor moving a borrow changes what it is of
        "_ = g.next(); let mut p = &mut g; look(p); let x = move g; _ = x;",
        "let p = &mut g; _ = p.next(); let q = move p; look(q); let x = move g; _ = x;",
        // On one path it was still `g`, or it was when it ran
        "let mut p = ^mut g; if (k == 1) { p = ^mut h; } _ = p.next(); let x = move g; _ = x;",
        "let mut p = ^mut g; _ = p.next(); p = ^mut h; let x = move g; _ = x;")};
    CAPTURE(body);
    constexpr std::string_view AROUND{
        "let mut g = walks(1); let mut h = walks(2); let mut k: i32 = 1;"
        "_ = &mut h; _ = &mut k; {} return 3;"};
    CHECK(helpers::raised(program(fmt::format(AROUND, body)), sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::compile_and_run(program(fmt::format(
              AROUND, "let mut p = ^mut g; p = ^mut h; _ = p.next(); let x = move g; _ = x;"))) ==
          3);
}

TEST_CASE("Making a future runs nothing of what it was lent") {
    constexpr std::string_view LATER{R"(
const walks = gen fn(n: i32): i32 { for (0..3) |x| { yield n + x; } };
const later = gen fn(g: &mut auto): i32 { yield g.next()!; };
pub const main = fn(): i32 {
    let mut g = walks(1);
    { let mut f = later(&mut g); _ = &mut f; %s }
    let mut h = move g;
    return h.next()!;
};
)"};
    const auto                 with{[&](std::string_view run) {
        std::string source{LATER};
        return source.replace(source.find("%s"), 2, run);
    }};
    CHECK(helpers::compile_and_run(with("")) == 1);
    CHECK(helpers::raised(with("_ = f.next();"), sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::raised(with("let mut e = move f; _ = e.next();"),
                          sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("A function that runs what it lets go of doesn't only let go of it") {
    CHECK(helpers::raised(R"(
const walks = gen fn(n: i32): i32 { for (0..3) |x| { yield n + x; } };
const ends = fn(g: auto): void { let mut own = move g; _ = own.next(); builtin.mem_forget(move own); };
const runs = fn(g: @TypeOf(walks(1))): void { let mut own = move g; _ = &mut own; _ = own; };
pub const main = fn(): i32 { let mut g = walks(1); _ = g.next(); ends(move g); _ = &runs; return 4; };
)",
                          sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("A call through the type, or through a `dyn`, starts what it is lent") {
    CHECK(helpers::raised(program("let mut h: Held = .{ .g = walks(1), .n = 0 }; Held.run(&mut h);"
                                  "let k = move h; _ = k; return 0;"),
                          sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::raised(fmt::format(R"({}
const Runs = interface {{ pub const go = fn(&self, g: &mut Walk): void; }};
const R = struct {{ n: i32 }};
impl Runs for R {{ pub const go = fn(&self, g: &mut Walk): void {{ _ = self; _ = g; }}; }}
pub const main = fn(): i32 {{
    let r: R = .{{ .n = 1 }};
    let d: &dyn Runs = &r;
    let mut g = walks(1);
    d.go(&mut g);
    let x = move g;
    _ = x;
    return 0;
}};
)",
                                      WALKS),
                          sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("A stream that was polled stays") {
    CHECK(helpers::raised(R"(
const work = async gen fn(): i32 { yield 3; };
const go = fn(cx: &mut builtin.Context): void {
    let mut s = work();
    _ = s.poll_next(cx);
    let t = move s;
    _ = t;
};
pub const main = fn(): i32 { _ = &go; return 0; };
)",
                          sema::error::STARTED_FRAME_MOVED));
}

// Runs a block with a generator `g` of its own around it, then moves `g`
constexpr std::string_view IN_BLOCK{R"({}
const Lent = struct<'r> {{ p: &'r mut Walk, pub const go = fn(self): void {{ _ = self.p.next(); }}; }};
const Aimed = struct {{ p: ^mut Walk }};
const run = fn(s: &mut Lent): void {{ _ = s.p.next(); }};
const take = fn(s: Lent): void {{ _ = s.p.next(); }};
const keep = fn(s: Lent): void {{ _ = s; }};
pub const main = fn(): i32 {{
    let mut g = walks(1);
    let mut h = walks(2);
    _ = &mut h;
    _ = &run; _ = &take; _ = &keep;
    {{ {} }}
    let mut x = move g;
    return x.next()!;
}};
)"};

TEST_CASE("A borrow that was moved or put in something still leads where it did") {
    const std::string_view body{
        GENERATE("let p = &mut g; let q = move p; _ = q.next();",
                 "let p = &mut g; let mut r = move p; let q = move r; _ = q.next();",
                 "let s: Lent = .{ .p = &mut g }; _ = s.p.next();",
                 "let s: Lent = .{ .p = &mut g }; let t = move s; _ = t.p.next();",
                 "let p = &mut g; let s: Lent = .{ .p = move p }; let q = move s.p; _ = q.next();",
                 "let mut s: Aimed = .{ .p = ^mut h }; s.p = ^mut g; _ = s.p.next();",
                 "let ps = [_]^mut Walk{ ^mut h, ^mut g }; _ = ps[1].next();",
                 "let mut s: Lent = .{ .p = &mut g }; run(&mut s);",
                 "let s: Lent = .{ .p = &mut g }; take(move s);",
                 "let s: Lent = .{ .p = &mut g }; s.go();",
                 "take(.{ .p = &mut g });")};
    CAPTURE(body);
    CHECK(helpers::raised(fmt::format(IN_BLOCK, WALKS, body), sema::error::STARTED_FRAME_MOVED));
}

TEST_CASE("A borrow that was put in something and not run starts nothing") {
    const std::string_view body{
        GENERATE("let s: Lent = .{ .p = &mut g }; keep(move s);",
                 "let mut s: Aimed = .{ .p = ^mut g }; s.p = ^mut h; _ = s.p.next();",
                 "let ps = [_]^mut Walk{ ^mut h, ^mut g }; _ = ps[0].next();",
                 // What it leads to is new again
                 "let s: Lent = .{ .p = &mut g }; _ = s.p.next(); s.p = walks(1);")};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(fmt::format(IN_BLOCK, WALKS, body)) == 1);
}

TEST_CASE("A store through a pointer that may be of two places is one in each") {
    constexpr std::string_view STORE{R"(
const walks = gen fn(n: i32): i32 {{ for (0..3) |x| {{ yield n + x; }} }};
const later = gen fn(g: &mut auto): i32 {{ yield g.next()!; }};
pub const main = fn(): i32 {{
    let mut k: i32 = 1;
    _ = &mut k;
    let mut g = walks(1);
    let mut y = walks(2);
    let mut z = walks(3);
    {{
        let mut a = later(&mut y);
        let mut b = later(&mut z);
        let mut p = ^mut a;
        if (k == 1) {{ p = ^mut b; }}
        *p = later(&mut g);
        {}
    }}
    let mut h = move g;
    return h.next()!;
}};
)"};
    CHECK(helpers::raised(fmt::format(STORE, "_ = p.next();"), sema::error::STARTED_FRAME_MOVED));
    CHECK(helpers::compile_and_run(fmt::format(STORE, "")) == 1);
}

TEST_CASE("A pointer that may be of many items leads to each of them") {
    const auto  last{GENERATE(0, 1, 2, 3, 4, 5, 6)};
    std::string body{"let mut k: i32 = 1; _ = &mut k; let mut gs = [_]Walk{"};
    for (i32 i{0}; i < 7; ++i) { body += fmt::format("walks({}),", i); }
    body += "}; let mut p = ^mut gs[0];";
    for (i32 i{1}; i < 7; ++i) { body += fmt::format("if (k == {0}) {{ p = ^mut gs[{0}]; }}", i); }
    body += "_ = p.next();";
    // All but one of them are new again
    for (i32 i{0}; i < 7; ++i) {
        if (i != last) { body += fmt::format("gs[{}] = walks(1);", i); }
    }
    CAPTURE(last);
    CHECK(helpers::raised(program(body + "let hs = move gs; _ = hs; return 0;"),
                          sema::error::STARTED_FRAME_MOVED));
}

} // namespace ghoti::tests
