#pragma once

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/module/text_shift.hh"

namespace ghoti::lsp {

// Fills `after`'s LSP tables and diagnostics outside its changed bodies from `before`, the same
// module as a parent analyzed it. `manager` holds `after` and each revised file's shift.
//
// False when the two parses don't line up outside those bodies, which leaves `after` as it was
[[nodiscard]] auto carry_results(const mod::module_t&       before,
                                 mod::module_t&             after,
                                 const mod::text_shift&     shift,
                                 const mod::module_manager& manager) -> bool;

// `diagnostic` where its text is now, if it is reported in `before`. None when its text is gone
[[nodiscard]] auto carried(const sema::diagnostic&    diagnostic,
                           const mod::module_t&       before,
                           const mod::module_t&       after,
                           const mod::text_shift&     shift,
                           const mod::module_manager& manager) -> stdx::option<sema::diagnostic>;

} // namespace ghoti::lsp
