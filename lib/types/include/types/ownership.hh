#pragma once

#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/type.hh"

namespace ghoti::types {

// Whether `t` is a frame or holds one by value, which may then hold addresses into itself
[[nodiscard]] auto is_pinned(const type& t) noexcept -> bool;

// The types declared `@[move_only]`
using move_only_set = ankerl::unordered_dense::set<const type*>;

// The types that implement `Drop`
using drop_set = ankerl::unordered_dense::set<const type*>;

// Whether `t` implements `Drop` or holds a value that does, so its scope has something to drop
[[nodiscard]] auto needs_drop(const drop_set& drops, const type& t) noexcept -> bool;

// The types declared `@[must_release]`, or whose condition for it holds
using must_release_set = ankerl::unordered_dense::set<const type*>;

// Whether `t` is in `marked` or holds such a value, in a frame too if `frames` may be laid out
[[nodiscard]] auto must_release(const must_release_set& marked, const type& t, bool frames = true)
    -> bool;

// What keeps a type itself from being copied, whatever it holds
enum class copy_bar : u8 {
    MARKED,        // declared `@[move_only]`
    FRAME,         // a generator's or a future's frame
    PINNED,        // a `@[pinned]` struct
    MUTABLE_FIELD, // a struct with a `mut` field
};
// What bars `t` itself from a copy, none when only something it holds could
[[nodiscard]] auto copy_bar_of(const move_only_set& marked, const type& t) noexcept
    -> stdx::option<copy_bar>;

// Whether `t` is in `marked` or holds such a value, so a by-value use of one needs `move`
[[nodiscard]] auto is_move_only(const move_only_set& marked, const type& t) noexcept -> bool;
// The way from `t` to the move-only value it holds, like `.conn.fd`: empty when `t` is marked
[[nodiscard]] auto move_only_path(const move_only_set& marked, const type& t) -> std::string;
// The marked type at the end of that path
[[nodiscard]] auto move_only_root(const move_only_set& marked, const type& t) noexcept
    -> stdx::option<const type&>;

// Whether `t` is a struct with a `mut` field or holds one by value, so it changes behind `&t`
[[nodiscard]] auto holds_mutable_field(const type& t) noexcept -> bool;

// Gives `frame` the layout its split body made and the types it keeps, once
auto settle_frame(type& frame, type& layout, std::vector<gsl::not_null<type*>> kept = {}) -> void;
// What `frame` is laid out as, settling it first when it has a way to
[[nodiscard]] auto frame_layout(const type& frame) -> stdx::option<type&>;

} // namespace ghoti::types
