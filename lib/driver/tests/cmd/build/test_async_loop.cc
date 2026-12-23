#include <chrono>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "support/path_utils.hh"
#include "support/subprocess.hh"
#include "support/tempfile.hh"

namespace ghoti::tests {

namespace {

using namespace std::chrono_literals;

// Runs `program` with `ghoti run`, giving its exit code and everything it printed
[[nodiscard]] auto run_program(std::string_view program) -> std::pair<u32, std::string> {
    const tempdir dir{"async_loop"};
    dir.write("main.gh", program);
    const auto log{dir.path / "run.log"};
    // The first run of a fresh compiler install fills its caches, which takes a while
    const auto code{spawn_child_logged(
        mock_argv{ghoti_binary_path().string(), "run", (dir.path / "main.gh").string()},
        log,
        300s)};
    REQUIRE(code);
    return {*code, path_utils::read_file(log)};
}

} // namespace

TEST_CASE("A loop's run panics when nothing left could wake the future it runs") {
    const auto [code, said]{run_program(R"(
        import std;

        const Stuck = struct {
            pub const poll = fn(&mut self, cx: &mut std.async.Context): std.async.Poll(void) {
                _ = self;
                _ = cx;
                return .pending;
            };
            pub const poll_cancel = fn(
                &mut self,
                cx: &mut std.async.Context,
            ): std.async.Poll(std.Option(void)) {
                _ = self;
                _ = cx;
                return .{ .ready = .none };
            };
        };
        impl std.async.Future for Stuck {
            const Output = void;
        }

        pub const main = fn(): void {
            let mut ev = std.async.Loop.init_virtual(std.heap.page_allocator);
            ev.run(Stuck{})!;
        };
    )")};
    INFO(said);
    CHECK(code != 0U);
    CHECK(said.contains("the loop has nothing left that could wake the future it runs"));
}

TEST_CASE("A loop's deinit panics in safe builds when a task was never finished with") {
    const auto [code, said]{run_program(R"(
        import std;

        const nap = async fn(ev: &mut std.async.Loop): void {
            std.async.sleep(ev, std.time.Duration.from_millis(5)).await;
        };

        const leak = async fn(ev: &mut std.async.Loop): void {
            _ = ev.spawn(nap(ev))!;
        };

        pub const main = fn(): void {
            let mut ev = std.async.Loop.init_virtual(std.heap.page_allocator);
            defer ev.deinit();
            ev.run(leak(&mut ev))!;
        };
    )")};
    INFO(said);
    CHECK(code != 0U);
    CHECK(said.contains("the loop ended with tasks no handle or group finished"));
}

} // namespace ghoti::tests
