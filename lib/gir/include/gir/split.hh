#pragma once

#include <functional>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/builder.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "types/alignment.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::gir {

// The field holding a frame's state, ahead of what its body keeps
constexpr u32 FRAME_STATE_FIELD{0};
// The state of a frame whose body has finished, which its body stores itself
constexpr u32 FRAME_FINISHED{~u32{0}};

// How `split` laid out a body's frame
struct split_frame {
    // An `extern` tuple: the state, each parameter, then the spaces kept locals share
    types::type& layout;
    // The field each of the body's parameters that `out` doesn't take is kept in, in order
    std::vector<u32> param_fields;
    // States `1..=resume_points` resume after the suspend of that number, in segment order
    u32 resume_points;
    // The type of each value kept in a space it shares, which the layout may not show
    std::vector<gsl::not_null<types::type*>> shared{};
};

// The types a frame is built from, made by whoever owns the type pool
class frame_types {
  public:
    frame_types()                                      = default;
    frame_types(const frame_types&)                    = delete;
    frame_types(frame_types&&)                         = delete;
    auto operator=(const frame_types&) -> frame_types& = delete;
    auto operator=(frame_types&&) -> frame_types&      = delete;
    virtual ~frame_types()                             = default;

    [[nodiscard]] virtual auto int_type(u16 bits, bool is_signed) const -> types::type& = 0;
    [[nodiscard]] virtual auto builtin(types::type_kind kind) const -> types::type&     = 0;
    [[nodiscard]] virtual auto mut_pointer(types::type& pointee) const -> types::type&  = 0;
    // A mutable `[size]u8`
    [[nodiscard]] virtual auto byte_array(usize size) const -> types::type& = 0;
    [[nodiscard]] virtual auto
    tuple(gsl::span<const gsl::not_null<types::type*>>    elements,
          bool                                            is_extern,
          gsl::span<const stdx::option<types::alignment>> alignments) const -> types::type& = 0;
    [[nodiscard]] virtual auto pool() const -> ip::pool&                                    = 0;
};

// Emits what a finished frame gives, where `split` asks for it
using finished_value = std::function<value(builder&)>;

// A type's size and alignment in bytes
struct measured {
    usize size;
    usize align;
};

// Measures a kept type, none for one that can't be yet, which then shares no space
using measure_fn = std::function<stdx::option<measured>(const types::type&)>;

// Whether `body` looks at `cancelling` itself as it starts, or a frame cancelled then just finishes
enum class start_mode : u8 {
    FINISHES,
    RUNS,
};

// Writes `body(frame, cancelling, passed..., kept...)` as `out(frame, cancelling, passed...)`
[[nodiscard]] auto split(const function&       body,
                         function&             out,
                         const frame_types&    factory,
                         const finished_value& finished = {},
                         const measure_fn&     measure  = {},
                         start_mode            start    = start_mode::FINISHES) -> split_frame;

} // namespace ghoti::gir
