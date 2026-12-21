#pragma once

#include <semaphore>
#include <vector>

#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/sema/analysis/comptime.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/types/ip/index.hh"
#include "support/stack_thread.hh"

namespace ghoti::sema::analysis {

// What a resume asks of a compile-time frame
struct resume_request {
    // Stop at the suspension the frame is at, running its pending `defer`s
    bool cancelling{false};
    // The `&mut Context` a future is polled with
    stdx::option<ip::index> context{};
    // End the frame without running anything, since the analysis is ending
    bool tear_down{false};
};

// A frame made at compile time, its body on a thread that only runs while the analysis waits
struct continuation {
    enum class state : u8 {
        FRESH,
        RUNNING,
        SUSPENDED,
        FINISHED,
    };

    continuation(instance& frame_fn, generator_info& frame_gen) noexcept
        : fn{&frame_fn}, gen{&frame_gen} {}
    MAKE_PINNED(continuation);

    gsl::not_null<instance*>       fn;
    gsl::not_null<generator_info*> gen;
    std::vector<ip::index>         args;
    state                          at{state::FRESH};

    // Set by a resume before the frame runs, and read by the suspension it wakes
    resume_request request{};
    // What the frame handed back when it last suspended or finished
    result<operand> handed{operand{}};
    // The compile-time calls the frame's own evaluation has open, kept while it's suspended
    std::vector<comptime_frame> calls{};
    // The runtime branches around where it was made, which its allocations are measured from
    u32 runtime_depth_base{0};
    // The `@setEval*Limit`s its body has set, kept while it's suspended
    eval_limits limits{};

    std::binary_semaphore   to_frame{0};
    std::binary_semaphore   to_resumer{0};
    stdx::box<stack_thread> thread{};
};

} // namespace ghoti::sema::analysis
