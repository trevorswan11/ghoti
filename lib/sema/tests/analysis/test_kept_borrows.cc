#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "helpers/analysis.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "module/memory_loader.hh"
#include "module/sema/error.hh"

namespace ghoti::tests {

namespace {

using sema::error;

// A loop that keeps what a task borrows once the task is let go of
constexpr std::string_view PRELUDE{R"(
const Task = fn<'ev, 'f>(comptime R: type): type {
    return struct {
        at: ^R,
        pub const join = fn(self): void { _ = self; };
        pub const detach = fn(self): void where 'f: 'ev { _ = self; };
    };
};
const Loop = struct {
    at: ^i32,
    pub const spawn = fn<'ev, 'f>(&'ev self, f: impl Fn(): auto): Task<'ev, 'f>(i32) where
        @TypeOf(f): 'f { _ = f; return .{ .at = self.at }; };
};
impl builtin.Drop for Loop { pub const drop = fn(&mut self): void { _ = self; }; }
const Owner = struct { n: i32, };
impl builtin.Drop for Owner { pub const drop = fn(&mut self): void { _ = self; }; }
)"};

[[nodiscard]] auto raised(std::string_view source) -> std::vector<error> {
    mod::memory_loader loader;
    loader.add(helpers::TEST_FILENAME, fmt::format("{}{}\n", PRELUDE, source));
    const auto         found{helpers::diagnostics_of(loader, helpers::TEST_FILENAME, {}, {})};
    std::vector<error> codes;
    for (const auto& reported : found.errors) {
        const auto code{reported.get_error()};
        if (code == error::BORROW_OUTLIVED || code == error::UNDECLARED_OUTLIVES) {
            codes.emplace_back(code);
        }
    }
    return codes;
}

[[nodiscard]] auto in_body(std::string_view body) -> std::vector<error> {
    CAPTURE(body);
    return raised(fmt::format("pub const run = fn(c: bool): void {{ _ = c; {} }};", body));
}

const std::vector OUTLIVED{error::BORROW_OUTLIVED};

} // namespace

TEST_CASE("What a call keeps for as long as another borrow has to last as long") {
    constexpr std::string_view LET_GO{"ev.spawn(fn(): void |&n| { _ = n; }).detach();"};
    const auto                 body{[&](std::string_view before, std::string_view after = "") {
        return in_body(fmt::format("{} {} {}", before, LET_GO, after));
    }};
    CHECK(body("let n = 1i32; let ev: Loop = .{ .at = nullptr };").empty());
    CHECK(body("let ev: Loop = .{ .at = nullptr }; let n = 1i32;") == OUTLIVED);
    CHECK(in_body(fmt::format("let ev: Loop = .{{ .at = nullptr }}; if (c) {{ let n = 1i32; {} }}",
                              LET_GO)) == OUTLIVED);
    CHECK(in_body(fmt::format("let n = 1i32; if (c) {{ let ev: Loop = .{{ .at = nullptr }}; {} }}",
                              LET_GO))
              .empty());
    // As the loop itself does
    CHECK(in_body("let ev: Loop = .{ .at = nullptr }; "
                  "ev.spawn(fn(): void |&ev| { _ = ev.at; }).detach();")
              .empty());
    // Waiting for it keeps nothing
    CHECK(in_body("let ev: Loop = .{ .at = nullptr }; let n = 1i32; "
                  "ev.spawn(fn(): void |&n| { _ = n; }).join();")
              .empty());
    CHECK(in_body("let ev: Loop = .{ .at = nullptr }; ev.spawn(fn(): void {}).detach();").empty());
}

TEST_CASE("What was kept can't be let go of while its keeper lasts") {
    constexpr std::string_view KEPT{"let o: Owner = .{ .n = 1 }; let ev: Loop = .{ .at = nullptr "
                                    "}; ev.spawn(fn(): void |&o| { _ = o.n; }).detach();"};
    CHECK(in_body(fmt::format("{} builtin.drop(move o);", KEPT)) == OUTLIVED);
    CHECK(in_body(fmt::format("{} if (c) builtin.drop(move o);", KEPT)) == OUTLIVED);
    CHECK(in_body(fmt::format("{} builtin.drop(move ev); builtin.drop(move o);", KEPT)).empty());
}

TEST_CASE("A parameter's borrow is kept only as its signature says") {
    const auto with{[](std::string_view signature) {
        return raised(fmt::format(
            "pub const go = fn{} {{ ev.spawn(fn(): void |n| {{ _ = n; }}).detach(); }};",
            signature));
    }};
    CHECK(with("(ev: &Loop, n: &i32): void") == std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("<'ev, 'n>(ev: &'ev Loop, n: &'n i32): void where 'n: 'ev").empty());
    // Neither asks for more than that both last as long as the call
    CHECK(with("<'ev, 'n: 'ev>(ev: &'ev Loop, n: &'n i32): void") ==
          std::vector{error::UNDECLARED_OUTLIVES});
    CHECK(with("<'a>(ev: &'a Loop, n: &'a i32): void") == std::vector{error::UNDECLARED_OUTLIVES});
    // What the function makes itself is gone before its caller's loop is
    CHECK(raised("pub const go = fn(ev: &Loop): void { let n = 1i32; "
                 "ev.spawn(fn(): void |&n| { _ = n; }).detach(); };") == OUTLIVED);
}

TEST_CASE("An interface's method may bound its regions, and a call through it is checked") {
    constexpr std::string_view SPAWNS{
        "const Spawns = interface { pub const start = fn<'ev, 'f>(&'ev self, f: auto): "
        "Task<'ev, 'f>(@TypeOf(f)) where @TypeOf(f): 'f; }; "
        "impl Spawns for Loop { pub const start = fn<'ev, 'f>(&'ev self, f: auto): "
        "Task<'ev, 'f>(@TypeOf(f)) where @TypeOf(f): 'f { _ = f; return .{ .at = nullptr }; }; } "};
    CHECK(raised(fmt::format("{}pub const run = fn(ev: &impl Spawns): void {{ let n = 1i32; "
                             "ev.start(&n).detach(); }}; "
                             "pub const main = fn(): void {{ let ev: Loop = .{{ .at = nullptr }}; "
                             "run(&ev); }};",
                             SPAWNS)) == OUTLIVED);
    CHECK(raised(fmt::format("{}pub const run = fn(ev: &impl Spawns): void {{ let n = 1i32; "
                             "ev.start(&n).join(); }}; "
                             "pub const main = fn(): void {{ let ev: Loop = .{{ .at = nullptr }}; "
                             "run(&ev); }};",
                             SPAWNS))
              .empty());
}

TEST_CASE("Each loop that keeps a borrow counts, and a closure keeps nothing of one call") {
    CHECK(
        raised("const take = fn(x: auto): void { _ = x; }; pub const run = fn(): void { let o: "
               "Owner = .{ .n = 1 }; let a: Loop = .{ .at = "
               "nullptr }; let b: Loop = .{ .at = nullptr }; let r = &o; a.spawn(fn(): void |r| { "
               "_ = r; }).detach(); b.spawn(fn(): void |r| { _ = r; }).detach(); "
               "take(move a); take(move o); };") == OUTLIVED);
    CHECK(raised("const go = fn(f: impl Fn(n: &i32): void): void { let n = 1i32; f(&n); }; "
                 "pub const run = fn(): void { let ev: Loop = .{ .at = nullptr }; "
                 "go(fn(n: &i32): void |&ev| { ev.spawn(fn(): void |n| { _ = n; }).detach(); }); "
                 "};") == std::vector{error::UNDECLARED_OUTLIVES});
    // The loop a reference leads to is the loop
    CHECK(raised("const App = struct { ev: Loop, n: i32 }; pub const run = fn(): void { let n = "
                 "1i32; let app: App = .{ .ev = .{ .at = nullptr }, .n = 0 }; let a = &app; "
                 "a.ev.spawn(fn(): void |&n| { _ = n; }).detach(); };")
              .empty());
}

} // namespace ghoti::tests
