#pragma once

#include <atomic>
#include <stdx/hash.hh>
#include <string>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/module.hh"
#include "module/fingerprint.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/text_shift.hh"
#include "sema/astgen/astgen.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"
#include "types/ip/index.hh"

namespace ghoti::sema {

// A module whose text differs from a parent layer's only inside function and test bodies.
//
// Only those bodies are analyzed again, and everything else about the module is the parent's
struct body_revision {
    // One changed body, by the declaration or test written around it in the new AST
    using body = mod::body_changes::body;

    // The module as a parent layer analyzed it
    gsl::not_null<const mod::module_t*> before;
    // The module as it is now, one of the layer's own
    gsl::not_null<const mod::module_t*> after;
    // In source order. None when only comments or spacing changed
    std::vector<body> bodies;
    // The tokens both texts hold, for carrying a location from the old one to the new
    std::vector<mod::kept_token> kept;

    // How the old text's locations lie in the new
    [[nodiscard]] auto shift() const -> mod::text_shift {
        std::vector<mod::moved_body> moved;
        moved.reserve(bodies.size());
        for (const auto& each : bodies) { moved.emplace_back(each.at); }
        return mod::text_shift{before->source, after->source, std::move(moved), kept};
    }
};

// How `after` differs from `before` when the only tokens that changed are inside bodies the
// interface fingerprint leaves out given `read`. None when any other token did.
[[nodiscard]] auto revised_bodies(const mod::module_t&          before,
                                  const mod::lexed_tokens&      before_tokens,
                                  const mod::module_t&          after,
                                  const mod::comptime_read_set& read)
    -> stdx::option<body_revision>;

struct program {
    // Where `main`, the test runner and the entry code's view of the program are looked for
    gsl::not_null<const mod::module_t*>     root;
    gsl::span<const astgen::lowered_module> modules;
    // Co-analyzed programs (`root` first); each root + imports share linker scope (empty if solo)
    gsl::span<const gsl::not_null<const mod::module_t*>> roots{};
    // The modules analyzed only where their function bodies changed, in a layer over their old form
    gsl::span<const body_revision> revised{};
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
    // Whether that includes std's own, which only someone working on std has a use for
    bool library_tests{true};
    // Whether the outcome holds the program's GIR, which checking alone has no use for
    bool emit{true};
    // Modules an earlier analysis already checked, analyzed only where something reaches them
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> checked_before{};
    // Stops the analysis at its next declaration once set, leaving it incomplete
    stdx::option<const std::atomic<bool>&> cancel{};
};

using root_value_map = ankerl::unordered_dense::
    map<std::string, ip::index, stdx::string_transparent_hash, stdx::string_transparent_eq>;

// Either the program's GIR or the diagnostics that stopped it
struct outcome {
    stdx::option<gir::module_t> gir;
    sema::diagnostics           diagnostics;
    // Warnings, which leave the program's GIR in place
    sema::diagnostics warnings{};
    // The comptime value of each root-module declaration that resolved to one, by name
    root_value_map root_values{};
    // The C header `context::c_header_name` asked for
    stdx::option<std::string> c_header{};
    // Stopped by `analyze_options::cancel`, so nothing else here is complete
    bool cancelled{false};
    // A `body_revision` didn't line up with its old module, so the analysis must not be used
    bool misfit{false};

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
    // Those of `modules` that stand for a parent's module with only some bodies changed
    std::vector<body_revision> revised{};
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
