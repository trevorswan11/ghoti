#pragma once

#include <atomic>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/gir/module.hh"
#include "compiler/ip/index.hh"
#include "compiler/module/fingerprint.hh"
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
    // Co-analyzed programs (`root` first); each root + imports share linker scope (empty if solo)
    gsl::span<const gsl::not_null<const mod::module_t*>> roots{};
};

// The functions of each module whose bodies an analysis evaluated at compile time, by name
using comptime_reads =
    ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, mod::comptime_read_set>;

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

// The modules one layer analyzes, which it keeps alive with everything Sema makes for them
struct layer_input {
    // The layer's own modules, lowered: none of them a parent's
    std::vector<astgen::lowered_module> modules;
    // The programs analyzed together, the first standing in as `program::root`
    std::vector<gsl::not_null<const mod::module_t*>> roots;
};

// A finished analysis that others are layered over once it is frozen.
//
// Its context and module manager, and any layer under it, must outlive it
class layer {
  public:
    // Analyzes `input` over `parent`, which must be frozen or over nothing.
    // `ctx` is the layer's own context, itself layered over the parent's
    layer(sema::context&             ctx,
          layer_input                input,
          const analyze_options&     opts   = {},
          stdx::option<const layer&> parent = {});
    ~layer();
    layer(layer&&) noexcept;
    auto operator=(layer&&) noexcept -> layer&;

    // What the analysis reported. Its GIR stays with the layer, so `gir` is always empty
    [[nodiscard]] auto result() noexcept -> outcome&;
    // What ran at compile time in this analysis and those under it
    [[nodiscard]] auto comptime_read() const noexcept -> const comptime_reads&;
    // The layer's own modules as they were lowered
    [[nodiscard]] auto modules() noexcept -> gsl::span<astgen::lowered_module>;
    // Seals the layer and its context so others can be built over it. Not for a cancelled one
    auto               freeze() -> void;
    [[nodiscard]] auto is_frozen() const noexcept -> bool;
    // A hash of what a layer over this one must leave alone, the same before and after it runs
    [[nodiscard]] auto digest() const -> u64;

  private:
    struct state;

  private:
    stdx::box<state> state_;
};

} // namespace ghoti::sema
