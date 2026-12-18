#pragma once

#include <vector>

#include <stdx/types.hh>

#include "compiler/gir/function.hh"
#include "compiler/sema/type.hh"

namespace ghoti::sema { struct context; } // namespace ghoti::sema

namespace ghoti::gir {

// The field holding a frame's state, ahead of what its body keeps
constexpr u32 FRAME_STATE_FIELD{0};

// How `split` laid out a body's frame
struct split_frame {
    // An `extern` tuple: the state, then each parameter, slot and temporary kept across a suspend
    sema::type& layout;
    // The field each of the body's parameters after the first two is kept in, in order
    std::vector<u32> param_fields;
    // States `1..=resume_points` resume after the suspend of that number, in segment order
    u32 resume_points;
};

// Rewrites `body(frame, cancelling, params...)`, whose suspends return until it's called again,
// into `out(frame, cancelling)`, which continues where the frame's state says
[[nodiscard]] auto split(const function& body, function& out, sema::context& ctx) -> split_frame;

} // namespace ghoti::gir
