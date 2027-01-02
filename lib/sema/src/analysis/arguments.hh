#pragma once

#include <string>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/instance.hh"
#include "sema/uir/uir.hh"

namespace ghoti::sema::analysis {

// How many arguments a call of a function may write, its receiver left out
struct argument_count {
    usize least{0};
    usize most{0};
    // Ends in a pack or a C-variadic `...`, which takes any number of them
    bool open{false};

    [[nodiscard]] auto takes(usize given) const noexcept -> bool {
        return given >= least && (open || given <= most);
    }
};

// What the function `func` of `m` takes, where one with a default may be left off
[[nodiscard]] auto counted_arguments(const uir::module_t& m, uir::inst_id func) -> argument_count;
// What `fn` takes, by its type where nothing written declares it
[[nodiscard]] auto counted_arguments(const instance& fn) -> argument_count;

// The `comptime` parameters before all others, and what the ones after them take
struct leading_params {
    std::vector<uir::inst_id> params{};
    // Whether each has a default
    std::vector<bool> defaulted{};
    argument_count    rest{};

    [[nodiscard]] auto any_defaulted() const -> bool;
    // How many of them a call that writes `given` arguments does, the rest leaving off first
    [[nodiscard]] auto written_by(usize given) const -> stdx::option<usize>;
};
[[nodiscard]] auto leading_of(const uir::module_t& m, uir::inst_id func) -> leading_params;

// Whether the default `body` is a literal, which is its value with nothing run to find it
[[nodiscard]] auto is_literal_default(const uir::module_t& m, gsl::span<const uir::inst_id> body)
    -> bool;

// Whether all a call leaves off after its first `given` is known as it is resolved
[[nodiscard]] auto settles_defaults(const uir::module_t& m, uir::inst_id func, usize given) -> bool;

// Whether every parameter a call of `func` leaves off after its first `given` has a default
[[nodiscard]] auto fills_defaults(const uir::module_t& m, uir::inst_id func, usize given) -> bool;

// Whether `@src()` is the default of a parameter after the first `given`, among those `at_comptime`
[[nodiscard]] auto
asks_its_place(const uir::module_t& m, uir::inst_id func, usize given, bool at_comptime) -> bool;

// Says that a call wrote `given` arguments where `count` are taken
[[nodiscard]] auto wrong_count(const argument_count& count, usize given) -> std::string;

} // namespace ghoti::sema::analysis
