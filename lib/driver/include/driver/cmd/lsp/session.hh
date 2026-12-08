#pragma once

#include <atomic>
#include <filesystem>
#include <ostream>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "compiler/module/error.hh"
#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/parse_cache.hh"
#include "compiler/sema/context.hh"

namespace ghoti::lsp {

// One full parse+sema pass over an overlay-backed module graph rooted at an entry file.
// Lenient: keep running sema over whatever parsed even with an unrelated syntax error
//
// Must be heap allocated since `ctx` holds a reference to `manager`
// that is only valid as long as this object's address never changes.
class analysis_session {
  public:
    // Files already in `cache` are borrowed rather than parsed again
    analysis_session(mod::overlay_loader&            loader,
                     std::ostream&                   error_stream,
                     stdx::option<mod::parse_cache&> cache = stdx::none) noexcept;
    ~analysis_session() = default;
    MAKE_MOVE_CONSTRUCTABLE_ONLY(analysis_session)

    // Runs the pipeline for `entry_path` and returns its module regardless of errors. A root an
    // earlier call checked in full is skipped, and `cancel` stops the analysis partway
    [[nodiscard]] auto analyze(const std::filesystem::path&           entry_path,
                               stdx::option<const std::atomic<bool>&> cancel = stdx::none)
        -> stdx::result<gsl::not_null<mod::module_t*>, mod::diagnostic>;

    // The same for every path in `entry_paths` at once: one analysis in which each is a program of
    // its own. Returns the roots that couldn't be loaded, each with why
    [[nodiscard]] auto analyze_all(gsl::span<const std::filesystem::path> entry_paths,
                                   stdx::option<const std::atomic<bool>&> cancel = stdx::none)
        -> std::vector<std::pair<std::filesystem::path, mod::diagnostic>>;

    MAKE_DEDUCING_GETTER(manager);
    MAKE_DEDUCING_GETTER(ctx);

  private:
    // Sema's analysis, recording names and types into each module's LSP tables
    auto run_sema(gsl::span<const gsl::not_null<mod::module_t*>> roots,
                  stdx::option<const std::atomic<bool>&>         cancel) -> void;

  private:
    mod::module_manager manager_;
    sema::context       ctx_;
    // Every module an analysis checked in full, which later roots only analyze where reached
    ankerl::unordered_dense::set<const mod::module_t*> checked_;
};

} // namespace ghoti::lsp
