#pragma once

#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// What compile-time memory holds: a whole value, none while it is undefined, and over it each
// element or field stored since, so a store into a long array touches only that element
struct comptime_contents {
    stdx::option<ip::index>                        whole;
    std::vector<std::pair<u32, comptime_contents>> parts; // sorted by element
};

// The serial of an allocation that has ended, which no address carries
constexpr u64 ENDED_ALLOC{std::numeric_limits<u64>::max()};

// A value a byte-addressed block holds at an offset, in its own type
struct heap_cell {
    u64                         byte;
    u64                         size;
    gsl::not_null<types::type*> type;
    comptime_contents           contents;
};

// A field of the global a byte-addressed block becomes: one of its values, or bytes between them
struct frozen_field {
    u64                         byte;
    u64                         size;
    gsl::not_null<types::type*> type;
    bool                        cell;
    // The frozen value, none while the block is being frozen or between values
    stdx::option<ip::index> value{};
};

// A `@comptimeAlloc` block, which lasts until the compilation ends
struct heap_block {
    u64 len;
    u64 alignment;
    // Where `@comptimeFree` freed it, for the notes of a later use
    stdx::option<diagnostic_note> freed{};
    // The read-only global it became when it reached a `const` or runtime code
    stdx::option<std::string> frozen{};
    // What the global holds, none while its contents are still being frozen
    stdx::option<ip::index> frozen_value{};
    // Values by byte offset, sorted, once the block is used as bytes rather than as one array
    stdx::option<std::vector<heap_cell>> cells{};
    // The fields of the global a byte-addressed block became, by offset
    std::vector<frozen_field> frozen_fields{};
};

// Mutable compile-time state, which only stores change
struct comptime_alloc {
    // None until an untyped allocation's first store gives it one
    stdx::option<types::type&> type;
    comptime_contents          contents;
    // The analysis that owns it, which alone may store to it
    u32 frame;
    // The runtime branches around its declaration, which a store may not add to
    u32  runtime_depth;
    bool keeps_comptime_type;
    // A module-level `comptime let mut`, kept when the analysis that made it ends
    bool lasting{false};
    // The compile-time frame whose evaluation made it, none for the analysis's own
    stdx::option<u32> owner{};
    // Never reused, so an address of an ended allocation can't reach another
    u64                      serial{0};
    stdx::option<heap_block> heap{};
    // The parts of it a `@[releases]` call released, each by the steps that lead to it
    std::vector<std::vector<u32>> released{};
};

struct memo_key;

// One compile-time call in progress, for the recursion limit and the notes of its errors
struct comptime_frame {
    gsl::not_null<const unit*>     caller;
    source                         call_src;
    gsl::not_null<const memo_key*> key;
    // Allocations from here on belong to the call, so storing below it makes the call impure
    u32  alloc_base;
    bool impure{false};
    // It took an arm or a value only a compile-time call gets
    bool differs_at_runtime{false};
};

// A memoized compile-time call
struct memo_key {
    gsl::not_null<const instance*> fn;
    std::vector<ip::index>         args;

    [[nodiscard]] auto operator==(const memo_key&) const noexcept -> bool = default;
};

struct memo_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const memo_key& key) const noexcept -> u64;
};

} // namespace ghoti::sema::analysis
