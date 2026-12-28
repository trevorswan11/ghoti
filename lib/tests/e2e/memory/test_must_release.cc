#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/types.hh>

#include "helpers/codegen.hh"

namespace ghoti::tests {

namespace {

// A `Task` that says how it was released, holding a `Tag` that says when it is dropped
constexpr std::string_view PRELUDE{R"(
let mut LOG: i32 = 0;
const note = fn(id: i32): void { LOG = LOG * 10 + id; };
const Tag = struct { id: i32 };
impl builtin.Drop for Tag { pub const drop = fn(&mut self): void { note(self.id); }; }
@[must_release] const Task = struct {
    tag: Tag,
    pub const join = fn(self): void { note(7); };
    pub const wait = @[releases] fn(&mut self): void { note(8); };
};
const spawn = fn(id: i32): Task { return .{ .tag = .{ .id = id } }; };
)"};

// Whether `run` logs `expected`, a digit for each step
[[nodiscard]] auto logs(std::string_view run, i32 expected) -> bool {
    return helpers::compile_and_run(
               fmt::format("{}{}\npub const main = fn(): i32 {{ run(); return if (LOG == {}) 0 "
                           "else 1; }};\n",
                           PRELUDE,
                           run,
                           expected)) == 0;
}

} // namespace

TEST_CASE("What a released value holds is dropped after its release") {
    CHECK(logs("const run = fn(): void { let t = spawn(1); t.join(); note(2); };", 712));
    CHECK(logs("const run = fn(): void { let mut t = spawn(1); t.wait(); };", 81));
    CHECK(logs("const run = fn(): void { let mut t = spawn(1); defer t.wait(); };", 81));
}

TEST_CASE("A future given a value to release starts its body even when it is cancelled first") {
    constexpr std::string_view cancel{R"(
const wake = fn(_: ^mut opaque, _: usize): void {};
const Never = struct { n: i32 };
impl builtin.Future for Never {
    const Output = void;
    pub const poll = fn(&mut self, _: &mut builtin.Context): builtin.Poll(void) { _ = self; return .pending; };
    pub const poll_cancel = fn(&mut self, _: &mut builtin.Context): builtin.Poll(builtin.Option(void)) { _ = self; return .ready(.none); };
}
const work = async fn(t: Task): void { defer t.join(); Never{ .n = 1 }.await; };
const run = fn(): void {
    let mut cx: builtin.Context = .{ .waker = .{ .ctx = @ptrCast(^mut LOG), .wake_fn = wake } };
    let mut f = work(spawn(1));
    let mut turns: i32 = 0;
    while (!f.poll_cancel(&mut cx).is_ready()) { turns += 1; }
    note(turns);
    builtin.mem_forget(move f);
};
)"};
    CHECK(logs(cancel, 710));
}

} // namespace ghoti::tests
