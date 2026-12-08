#pragma once

#include <atomic>
#include <string>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>

#include "compiler/gir/module.hh"
#include "compiler/ip/index.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

struct program {
    // Where `main`, the test runner and the entry code's view of the program are looked for
    gsl::not_null<const mod::module_t*>     root;
    gsl::span<const astgen::lowered_module> modules;
    // The programs analyzed together, `root` first. Each is a root and what it imports, and two
    // declarations meet at the linker only within one. Empty for `root` alone
    gsl::span<const gsl::not_null<const mod::module_t*>> roots{};
};

struct analyze_options {
    // Every non-generic declaration is a root, not only what `main`, exports and tests reach
    bool check_all{true};
    // Records each name's type and what each member access reaches into the modules' LSP tables
    bool index{false};
    // Under `check_all`, a test build also analyzes the tests of every module it checks in full
    bool test_all{false};
    // Modules an earlier analysis already checked, analyzed only where something reaches them
    ankerl::unordered_dense::set<const mod::module_t*> checked_before{};
    // Stops the analysis at its next declaration once set, leaving it incomplete
    stdx::option<const std::atomic<bool>&> cancel{};
};

// Either the program's GIR or the diagnostics that stopped it
struct outcome {
    stdx::option<gir::module_t> gir;
    sema::diagnostics           diagnostics;
    // Warnings, which leave the program's GIR in place
    sema::diagnostics warnings{};
    // The comptime value of each root-module declaration that resolved to one, by name
    ankerl::unordered_dense::map<std::string, ip::index> root_values{};
    // Stopped by `analyze_options::cancel`, so nothing else here is complete
    bool cancelled{false};

    [[nodiscard]] auto succeeded() const noexcept -> bool { return gir.has_value(); }
};

// Analyzes `prog` into one GIR module, creating types and constants through `ctx`
[[nodiscard]] auto
analyze(sema::context& ctx, const program& prog, const analyze_options& opts = {}) -> outcome;

} // namespace ghoti::sema
