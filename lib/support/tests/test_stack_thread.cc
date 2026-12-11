#include <array>
#include <atomic>
#include <stop_token>

#include <catch2/catch_test_macros.hpp>
#include <stdx/types.hh>

#include "support/stack_thread.hh"

namespace ghoti::tests {

namespace {

// Recurses `depth` times with a few kilobytes of stack each, as compile-time evaluation does
auto deep(usize depth, volatile u8* sink) -> usize {
    std::array<volatile u8, 4'096> frame{};
    frame[depth % frame.size()] = static_cast<u8>(depth);
    *sink                       = frame[(depth * 7) % frame.size()];
    if (depth == 0) { return frame[0]; }
    return deep(depth - 1, sink) + frame[1];
}

} // namespace

TEST_CASE("An analysis thread has a stack far larger than a platform's default") {
    CHECK(ANALYSIS_STACK_SIZE >= 64UZ * 1'024 * 1'024);

    // About 16 MB of frames, past the default 1 MB on Windows and 8 MB on Linux
    std::atomic<bool> finished{false};
    {
        const stack_thread thread{[&](const std::stop_token&) {
            volatile u8 sink{0};
            finished = deep(4'000, &sink) >= 0;
        }};
    }
    CHECK(finished);
}

} // namespace ghoti::tests
