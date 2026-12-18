#pragma once

#include <functional>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/builder.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/sema/type.hh"

namespace ghoti::sema { struct context; } // namespace ghoti::sema

namespace ghoti::gir {

// The field holding a frame's state, ahead of what its body keeps
constexpr u32 FRAME_STATE_FIELD{0};
// The state of a frame whose body has finished, which its body stores itself
constexpr u32 FRAME_FINISHED{~u32{0}};

// How `split` laid out a body's frame
struct split_frame {
    // An `extern` tuple: the state, then each parameter, slot and temporary kept across a suspend
    sema::type& layout;
    // The field each of the body's parameters that `out` doesn't take is kept in, in order
    std::vector<u32> param_fields;
    // States `1..=resume_points` resume after the suspend of that number, in segment order
    u32 resume_points;
};

// Emits what a finished frame gives, where `split` asks for it
using finished_value = std::function<value(builder&)>;

// Writes `body(frame, cancelling, passed..., kept...)` as `out(frame, cancelling, passed...)`
[[nodiscard]] auto
split(const function& body, function& out, sema::context& ctx, const finished_value& finished = {})
    -> split_frame;

} // namespace ghoti::gir
