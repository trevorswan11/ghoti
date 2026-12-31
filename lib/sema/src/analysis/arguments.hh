#pragma once

#include <string>

#include <gsl/span>
#include <stdx/types.hh>

#include "sema/uir/uir.hh"

namespace ghoti::sema::analysis {

// How many arguments a call of a function may write, its receiver left out
struct argument_count {
    usize least{0};
    usize most{0};
    // Ends in a pack, which takes any number of them
    bool open{false};

    [[nodiscard]] auto takes(usize given) const noexcept -> bool {
        return given >= least && (open || given <= most);
    }
};

// What the function `func` of `m` takes, where one with a default may be left off
[[nodiscard]] auto counted_arguments(const uir::module_t& m, uir::inst_id func) -> argument_count;

// Whether the default `body` is a literal, which is its value with nothing run to find it
[[nodiscard]] auto is_literal_default(const uir::module_t& m, gsl::span<const uir::inst_id> body)
    -> bool;

// Whether every parameter a call of `func` leaves off after its first `given` has a default known
// while the call is resolved, being `comptime` or a literal
[[nodiscard]] auto settles_defaults(const uir::module_t& m, uir::inst_id func, usize given) -> bool;

// Whether every parameter a call of `func` leaves off after its first `given` has a default
[[nodiscard]] auto fills_defaults(const uir::module_t& m, uir::inst_id func, usize given) -> bool;

// Whether the default of a parameter after the first `given` is where the call is, by `@src()`
[[nodiscard]] auto asks_its_place(const uir::module_t& m, uir::inst_id func, usize given) -> bool;

// Says that a call wrote `given` arguments where `count` are taken
[[nodiscard]] auto wrong_count(const argument_count& count, usize given) -> std::string;

} // namespace ghoti::sema::analysis
