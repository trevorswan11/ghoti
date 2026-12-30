#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

// What gives out of a buffer, or holds on to it, only as it is run
constexpr std::string_view FRAMES{R"(
    const Buf = struct {
        p: ^mut i32,
        n: i32,
        @[invalidates] pub const grow = fn(&mut self): void { self.n += 1; self.items()[0] = self.n; };
        pub const items = fn(&mut? self): []mut? i32 { return @sliceFromPtr(self.p, 2); };
    };
    const W = struct<'r> {
        b: &'r mut Buf,
        pub const grow = fn(&mut self): void { self.b.grow(); };
    };
    const Reader = struct<'r> {
        b: &'r mut Buf,
        cur: []'r i32,
        pub const fill = async fn(&mut self): void { self.b.grow(); self.cur = self.b.items(); };
        pub const grow = async fn(&mut self): void { self.b.grow(); };
    };
    const wake = fn(_: ^mut opaque, _: usize): void {};
    const run = fn(f: auto): @TypeOf(f).Output {
        let mut running = move f;
        let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut opaque, ^mut running), .wake_fn = wake } };
        loop { match (running.poll(&mut cx)) { .ready(|out|) => return out, .pending => {} } }
    };
    const first = async fn(b: &Buf): &i32 { return &b.items()[0]; };
    const held = async fn(w: &W): &i32 { return &w.b.items()[0]; };
    const value = async fn(b: &Buf): i32 { return b.items()[0]; };
    const outer = async fn(w: &W): &i32 { return held(w).await; };
    const made = fn(w: &W): impl builtin.Future(Output = &i32) { return held(w); };
    const refs = gen fn(b: &Buf): &i32 { yield &b.items()[0]; yield &b.items()[1]; };
    const under = gen fn(w: &W): &i32 { yield &w.b.items()[0]; yield &w.b.items()[1]; };
    // Holds what it walks from one item to the next, or only a borrow of the buffer
    const walks = gen fn(b: &Buf): i32 { for (b.items()) |x| { yield x; } };
    const walked = gen fn(w: &W): i32 { for (w.b.items()) |x| { yield x; } };
    // What runs where one of these is dropped, instead of resumed, reads what it holds
    const Tail = struct<'r> { s: []'r i32 };
    impl builtin.Drop for Tail { pub const drop = fn(&mut self): void { _ = self.s[0]; }; }
    const defers = gen fn(b: &Buf): i32 {
        let s = b.items(); defer { _ = s[0]; } yield s[0]; yield s[1]; };
    const drops = gen fn(b: &Buf): i32 {
        let t: Tail = .{ .s = b.items() }; yield t.s[0]; yield t.s[1]; };
    const nests = gen fn(b: &Buf): i32 { let mut g = defers(b); yield g.next()!; yield g.next()!; };
    const reads = gen fn(b: &Buf): i32 { for (0..2) |i| { yield b.items()[i]; } };
    const looks = gen fn(w: &W): i32 { for (0..2) |i| { yield w.b.items()[i]; } };
    const grows = gen fn(@[invalidates] b: &mut Buf): i32 {
        for (0..3) |_| { b.grow(); let s = b.items(); yield s[0]; b.n += s[1]; }
    };
)"};

[[nodiscard]] auto program(std::string_view body) -> std::string {
    return fmt::format(R"({}
        pub const main = fn(): i32 {{
            let mut xs = [_]i32{{ 1, 2 }};
            let mut b: Buf = .{{ .p = ^mut xs[0], .n = 5 }};
            let mut w: W = .{{ .b = &mut b }};
            _ = &mut w;
            {}
        }};
    )",
                       FRAMES,
                       body);
}

} // namespace

TEST_CASE("What a frame gives ends with the memory it lies in (#1804)") {
    const std::string_view taken{GENERATE("let kept = run(first(&b));",
                                          "let kept = run(held(&w));",
                                          "let kept = run(outer(&w));",
                                          "let kept = run(made(&w));",
                                          "let mut g = refs(&b); let kept = g.next()!;",
                                          "let mut g = under(&w); let kept = g.next()!;")};
    const std::string_view changed{
        GENERATE("b.grow();", "w.grow();", "if (b.n == 5) { b.grow(); }")};
    CAPTURE(taken, changed);
    CHECK(helpers::raised(program(fmt::format("{} {} return *kept;", taken, changed)),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(
              program(fmt::format("{} let n = *kept; {} return n;", taken, changed))) == 1);
}

TEST_CASE("What a frame holds as it waits ends with the memory it lies in") {
    const std::string_view given{GENERATE("walks(&b)", "walked(&w)")};
    CAPTURE(given);
    CHECK(helpers::raised(
        program(fmt::format("let mut g = {}; _ = g.next(); b.grow(); return g.next()!;", given)),
        sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(
        program(fmt::format("for ({}) |x| {{ b.grow(); _ = x; }} return 0;", given)),
        sema::error::BORROW_OUTLIVED));
    // Nothing is held before it is first run
    CHECK(helpers::compile_and_run(program(fmt::format(
              "let mut g = {}; b.grow(); return g.next()! * 10 + g.next()!;", given))) == 62);
}

TEST_CASE("Dropping a frame uses what it holds only where its body does") {
    const auto             after{[](std::string_view given) {
        return program(
            fmt::format("let mut g = {}(&b); let n = g.next()!; b.grow(); return n;", given));
    }};
    const std::string_view quiet{GENERATE("walks", "reads")};
    CAPTURE(quiet);
    CHECK(helpers::compile_and_run(after(quiet)) == 1);
    const std::string_view loud{GENERATE("defers", "drops", "nests")};
    CAPTURE(loud);
    CHECK(helpers::raised(after(loud), sema::error::BORROW_OUTLIVED));
    // Nor in what only holds it and drops it
    CHECK(helpers::compile_and_run(program("let mut gs = [_]@TypeOf(walks(&b)){ walks(&b) };"
                                           "let n = gs[0].next()!; b.grow(); return n;")) == 1);
    CHECK(helpers::raised(program("let mut gs = [_]@TypeOf(defers(&b)){ defers(&b) };"
                                  "let n = gs[0].next()!; b.grow(); return n;"),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(
              program("let mut o: builtin.Option(@TypeOf(walks(&b))) = .some(walks(&b));"
                      "let n = match (&mut o) { .some(|&mut g|) => g.next()!, .none => 0 };"
                      "b.grow(); return n;")) == 1);
    // Nor once it has run to its end
    CHECK(helpers::compile_and_run(
              program("let mut n: i32 = 0; let mut g = walks(&b);"
                      "while (g.next()) |x| { n += x; } b.grow(); return n;")) == 3);
}

TEST_CASE("A frame that holds nothing of a buffer asks nothing of it") {
    const auto [body, wanted]{GENERATE(table<std::string_view, u32>({
        {"let mut g = reads(&b); _ = g.next(); b.grow(); return g.next()!;", 2},
        {"let mut g = looks(&w); _ = g.next(); w.grow(); return g.next()!;", 2},
        {"let mut n: i32 = 0; for (reads(&b)) |x| { b.grow(); n += x; } return n;", 3},
        {"let f = value(&b); b.grow(); return run(move f);", 6},
        {"let f = first(&b); b.grow(); return *run(move f);", 6},
        {"let n = run(value(&b)); b.grow(); return n;", 1},
        // What it changes itself is its own to hold
        {"let mut g = grows(&mut b); _ = g.next(); _ = g.next(); return g.next()!;", 12},
        {"let mut n: i32 = 0; for (grows(&mut b)) |x| { n = x; } return n;", 12},
        {"let mut g = refs(&b); let n = *g.next()!; b.grow(); return n + *g.next()!;", 3},
    }))};
    CAPTURE(body);
    CHECK(helpers::compile_and_run(program(body)) == wanted);
}

TEST_CASE("What an async method leaves in its struct is known once it ran") {
    const auto             with{[](std::string_view body) {
        return program(
            fmt::format("let mut r: Reader = .{{ .b = &mut b, .cur = xs[0..0] }}; {}", body));
    }};
    const std::string_view bad{
        GENERATE("run(r.fill()); b.grow(); return r.cur[0];",
                 "run(r.fill()); run(r.grow()); return r.cur[0];",
                 "run(r.fill()); let c = r.cur; run(r.fill()); return c[0];")};
    CAPTURE(bad);
    CHECK(helpers::raised(with(bad), sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(with("run(r.fill()); run(r.fill()); return r.cur[0];")) == 7);
    CHECK(helpers::compile_and_run(
              with("let f = r.fill(); b.grow(); run(move f); return r.cur[0];")) == 7);
}

TEST_CASE("A borrow taken before an `.await` isn't read after what moved its memory") {
    const auto with{[](std::string_view body) {
        return fmt::format("{} const go = async fn(@[invalidates] b: &mut Buf): i32 {{ {} }};",
                           program("return run(go(&mut b));"),
                           body);
    }};
    CHECK(helpers::raised(with("let e = first(b).await; b.grow(); return *e;"),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(with("let e = *first(b).await; b.grow(); return e + b.n;")) ==
          7);
}

TEST_CASE("Frames that are run in turns each hold what they do while the others change it") {
    // Each reads a slice it holds past where it is suspended, which the other may move
    const std::string_view body{
        GENERATE("for (walks(&b), grows(&mut b)) |x, y| { _ = x + y; } return 0;",
                 "for (zip(walks(&b), grows(&mut b))) |x| { _ = x; } return 0;",
                 "let mut g = walks(&b); let mut h = grows(&mut b); return both(&mut g, &mut h);",
                 "return run(pair(late(&b), grown(&mut b)));")};
    CAPTURE(body);
    const std::string_view more{R"(
        const both = fn(@[invalidates] a: auto, @[invalidates] c: auto): i32 {
            _ = a.next(); _ = c.next(); return a.next()!; };
        const zip = gen fn(a: auto, c: auto): i32 { let mut x = move a; let mut y = move c;
            for (0..2) |_| { let n = x.next()!; _ = y.next(); yield n; } };
        const Tick = struct { done: bool = false };
        impl builtin.Future for Tick {
            const Output = void;
            pub const poll = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(void) {
                _ = cx; if (self.done) return .ready; self.done = true; return .pending; };
            pub const poll_cancel = fn(&mut self, cx: &mut builtin.Context): builtin.Poll(builtin.Option(void)) {
                _ = cx; return .ready(.none); };
        }
        const late = async fn(b: &Buf): i32 { let s = b.items(); Tick{}.await; return s[0]; };
        const grown = async fn(@[invalidates] b: &mut Buf): i32 { b.grow(); return 1; };
        const pair = async fn(a: auto, c: auto): i32 { let x = a.await; return x + c.await; };
    )"};
    CHECK(helpers::raised(program(body) + std::string{more}, sema::error::BORROW_OUTLIVED));
}

TEST_CASE("What runs a frame it only borrows has it hold what it does all the same") {
    const std::string_view body{GENERATE(
        "let mut g = walks(&b); let step = fn(): i32 |&mut g| { return g.next()!; }; _ = step();"
        "b.grow(); return step();",
        "let mut g = walks(&b); let step = fn(): i32 |&mut g| { return g.next()!; }; _ = step();"
        "b.grow(); return g.next()!;",
        "let mut g = walks(&b); let step = fn(_: auto): i32 |&mut g| { return g.next()!; };"
        "_ = step(0); b.grow(); return g.next()!;",
        "let mut g = walks(&b); let r = &mut g; _ = r.next(); b.grow(); return g.next()!;")};
    CAPTURE(body);
    CHECK(helpers::raised(program(body), sema::error::BORROW_OUTLIVED));
}

TEST_CASE(
    "What a frame holds from one turn of a loop to the next is told from what it takes again") {
    const auto with{[](std::string_view body) {
        return fmt::format("{} const it = gen fn(b: &Buf): i32 {{ {} }};",
                           program("let mut g = it(&b); _ = g.next(); b.grow(); return g.next()!;"),
                           body);
    }};
    CHECK(helpers::raised(with("let mut s = b.items(); for (0..3) |i| { let t = b.items();"
                               "let mut n: i32 = 5; if (i > 0) { n = s[0]; } s = t; yield n; }"),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(with("let mut s = b.items();"
                                        "for (0..3) |_| { yield s[0]; s = b.items(); }")) == 6);
}

TEST_CASE("Each part of what several frames give ends with the memory it lies in") {
    const auto with{[](std::string_view body) {
        return fmt::format(
            "{} {}",
            program(fmt::format("let mut ys = [_]i32{{ 3, 4 }};"
                                "let mut c: Buf = .{{ .p = ^mut ys[0], .n = 7 }}; {}",
                                body)),
            "const Gave = struct<'a, 'b> { a: &'a i32, b: &'b i32 };"
            "const pair = async fn(x: auto, y: auto): Gave { return .{ .a = x.await, .b = y.await "
            "}; };");
    }};
    CHECK(helpers::raised(with("let p = run(pair(first(&b), first(&c))); c.grow(); return *p.b;"),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::raised(with("let p = run(pair(first(&b), first(&c))); b.grow(); return *p.a;"),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("A slice that only one path takes again is still held on the other") {
    const std::string_view again{GENERATE("false", "true")};
    CAPTURE(again);
    CHECK(helpers::raised(
        fmt::format(
            "{} const it = gen fn(b: &Buf, again: bool): i32 {{ let mut s = b.items();"
            "yield 0; let kept = s; if (again) {{ s = b.items(); }} yield s[0]; _ = kept; }};",
            program(fmt::format("let mut g = it(&b, {}); _ = g.next(); b.grow(); return g.next()!;",
                                again))),
        sema::error::BORROW_OUTLIVED));
}

TEST_CASE("Dropping a future that waits uses what it holds only where its body does") {
    const auto with{[](std::string_view body) {
        return fmt::format(
            R"({}
            const Nap = struct {{ woke: bool }};
            impl builtin.Future for Nap {{
                const Output = void;
                pub const poll = fn(&mut self, _: &mut builtin.Context): builtin.Poll(void) {{
                    if (self.woke) return .{{ .ready = {{}} }}; self.woke = true; return .pending; }};
                pub const poll_cancel = fn(&mut self, _: &mut builtin.Context
                ): builtin.Poll(builtin.Option(void)) {{ _ = self; return .{{ .ready = .none }}; }};
            }}
            const inner = async fn(b: &Buf): i32 {{ {} }};
            const waits = async fn(b: &Buf): i32 {{ return inner(b).await; }};
            )",
            program("let mut f = waits(&b);"
                    "let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut opaque, "
                    "^mut b), .wake_fn = wake } }; _ = f.poll(&mut cx); b.grow(); return b.n;"),
            body);
    }};
    CHECK(helpers::compile_and_run(with("let s = b.items(); (Nap{ .woke = false }).await;"
                                        "return s[0];")) == 6);
    CHECK(helpers::raised(with("let s = b.items(); defer { _ = s[0]; }"
                               "(Nap{ .woke = false }).await; return s[0];"),
                          sema::error::BORROW_OUTLIVED));
}

TEST_CASE("What holds a frame may resume it as it is dropped") {
    const auto                 with{[](std::string_view body) {
        return fmt::format(R"({}
            const Wrap = fn(comptime G: type): type {{ return struct {{ g: G }}; }};
            impl(G: type) builtin.Drop for Wrap(G) where G: builtin.Iterator {{
                pub const drop = fn(&mut self): void {{ _ = self.g.next(); }}; }}
        )",
                           program(body));
    }};
    constexpr std::string_view KEPT{
        "let mut keeper: Wrap(@TypeOf(walks(&b))) = .{ .g = walks(&b) };"
        "let n = keeper.g.next()!; "};
    CHECK(helpers::raised(with(fmt::format("{} b.grow(); return n;", KEPT)),
                          sema::error::BORROW_OUTLIVED));
    CHECK(helpers::compile_and_run(with(
              fmt::format("let mut m: i32 = 0; {{ {} m = n; }} b.grow(); return m;", KEPT))) == 1);
}

} // namespace ghoti::tests
