#pragma once

#include <string>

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

// Says that a call wrote `given` arguments where `count` are taken
[[nodiscard]] auto wrong_count(const argument_count& count, usize given) -> std::string;

} // namespace ghoti::sema::analysis
