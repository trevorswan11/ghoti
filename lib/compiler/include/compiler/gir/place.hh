#pragma once

#include "compiler/gir/function.hh"
#include "compiler/gir/module.hh"

namespace ghoti::gir {

struct placement_options {
    // Whether the function may return through a result slot, which a body `split` runs on can't
    bool result_slot{true};
};

// Builds each result and temporary aggregate in the fresh slot or result slot that takes it
auto place_results(function& fn, placement_options options = {}) -> void;

// Places the results in each of the module's functions
auto place_results(module_t& mod) -> void;

} // namespace ghoti::gir
