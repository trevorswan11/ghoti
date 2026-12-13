#pragma once

#include <stdx/result.hh>
#include <stdx/types.hh>

namespace ghoti::driver {

// What a finished command does with what it built up
enum class teardown : u8 {
    FULL,
    // A one-shot command exits at once, leaving its memory for the OS to reclaim
    SKIP,
};

// Parses command line arguments and dispatches the input
auto launch(i32 argc, char** argv, teardown mode = teardown::FULL) -> i32;

} // namespace ghoti::driver
