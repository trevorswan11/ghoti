#pragma once

#include <atomic>
#include <filesystem>
#include <ostream>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/cmd/c_headers.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "module/error.hh"
#include "module/fingerprint.hh"
#include "module/module.hh"
#include "module/overlay_loader.hh"
#include "module/parse_cache.hh"
#include "sema/astgen/astgen.hh"
#include "sema/context.hh"
#include "sema/sema.hh"

namespace ghoti::lsp {

// One full parse+sema pass over an overlay-backed module graph rooted at an entry file.
// Lenient: keep running sema over whatever parsed even with an unrelated syntax error
//
// Must be heap allocated since `ctx` holds a reference to `manager`
// that is only valid as long as this object's address never changes.
class analysis_session {
  public:
    using module_roots = gsl::span<const gsl::not_null<mod::module_t*>>;
    // What this analysis reported in each module a parent session holds
    using parent_report_map = ankerl::unordered_dense::map<std::filesystem::path, layer_reports>;

    // How an attempt to analyze only some changed bodies over the parent ended
    enum class revised : u8 {
        DONE,
        // Something outside the bodies an interface leaves out changed, so nothing was analyzed
        MISFIT,
        CANCELLED,
    };

  public:
    // Files already in `cache` are borrowed rather than parsed again
    analysis_session(mod::overlay_loader&            loader,
                     std::ostream&                   error_stream,
                     stdx::option<mod::parse_cache&> cache  = stdx::none,
                     const analysis_config&          config = *default_analysis_config()) noexcept;
    // Analyzes over `parent`, which must be frozen and outlive this session
    analysis_session(mod::overlay_loader&            loader,
                     std::ostream&                   error_stream,
                     stdx::option<mod::parse_cache&> cache,
                     analysis_session&               parent) noexcept;
    ~analysis_session() = default;
    MAKE_MOVE_CONSTRUCTABLE_ONLY(analysis_session)

    // Analyzes `entry_path` (returns module even on error); skips checked roots, honors `cancel`
    [[nodiscard]] auto analyze(const std::filesystem::path&           entry_path,
                               stdx::option<const std::atomic<bool>&> cancel = stdx::none)
        -> stdx::result<gsl::not_null<mod::module_t*>, mod::diagnostic>;

    // Same for all `entry_paths` in one pass (each its own program); returns load errors per root.
    // `keep` freezes the analysis once it is done, so that others can be built over it
    [[nodiscard]] auto analyze_all(gsl::span<const std::filesystem::path> entry_paths,
                                   stdx::option<const std::atomic<bool>&> cancel = stdx::none,
                                   bool                                   keep   = false)
        -> std::vector<std::pair<std::filesystem::path, mod::diagnostic>>;

    // Analyzes `changed`, each a file of the frozen parent's, again only where its text differs
    // from the parent's, and takes the rest of each one's tables and diagnostics from the parent
    [[nodiscard]] auto revise(gsl::span<const std::filesystem::path> changed,
                              stdx::option<const std::atomic<bool>&> cancel) -> revised;

    // Lowers what `roots` reach of this session's own modules, keeping AstGen's errors in each
    [[nodiscard]] auto lower(module_roots roots, stdx::option<const std::atomic<bool>&> cancel)
        -> std::vector<sema::astgen::lowered_module>;

    // Checks `lowered` with every root a program and seals the result. False when cancelled
    [[nodiscard]] auto freeze(std::vector<sema::astgen::lowered_module> lowered,
                              module_roots                              roots,
                              stdx::option<const std::atomic<bool>&>    cancel) -> bool;

    [[nodiscard]] auto is_frozen() const noexcept -> bool { return layer_ && layer_->is_frozen(); }
    // A hash of what a session over this frozen one must leave alone
    [[nodiscard]] auto digest() const -> u64;

    // Leaves a library's unused names to the session over this one, which knows a user's files
    auto defer_library_unused() noexcept -> void { ctx_.defers_library_unused = true; }

    // Leaves std's own tests out even where std is what is analyzed
    auto skip_library_tests() noexcept -> void { library_tests_ = false; }

    [[nodiscard]] auto parent_reports_of() const noexcept -> const parent_report_map& {
        return parent_reports_;
    }

    // The tokens of one of this session's modules, lexed once for every revision of it
    [[nodiscard]] auto tokens_of(const mod::module_t& module) -> const mod::lexed_tokens&;

    MAKE_DEDUCING_GETTER(manager);
    MAKE_DEDUCING_GETTER(ctx);

  private:
    using lexed_token_map = ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>,
                                                         stdx::nullable_box<mod::lexed_tokens>>;

  private:
    // Sema's analysis, recording names and types into each module's LSP tables
    auto run_sema(module_roots roots, stdx::option<const std::atomic<bool>&> cancel, bool keep)
        -> void;

    // Whether `module` is one of std's
    [[nodiscard]] auto in_library(const mod::module_t& module) const -> bool;
    // Whether an analysis of `roots` takes in std's own tests, as one that starts in std does
    [[nodiscard]] auto wants_library_tests(module_roots roots) const -> bool;

    // Reports the unused names of `library`, a root whose own session left them to this one
    auto report_left_unused(const mod::module_t& library) -> void;

    // Sema over `lowered`, a layer when a parent is under it or `keep` holds on to the result
    [[nodiscard]] auto check(std::vector<sema::astgen::lowered_module> lowered,
                             module_roots                              roots,
                             stdx::option<const std::atomic<bool>&>    cancel,
                             bool                                      keep) -> bool;

    // Indexes names and hands each diagnostic to the module that shows it
    auto record(sema::outcome&                          out,
                gsl::span<sema::astgen::lowered_module> lowered,
                module_roots                            roots) -> void;

  private:
    stdx::option<analysis_session&> parent_;
    mod::module_manager             manager_;
    // Reads the C headers files import, for this session and every one built over it
    stdx::nullable_box<cmd::c_header_translator> c_headers_;
    sema::context                                ctx_;
    // The analysis itself, kept only by a session others are built over
    stdx::nullable_box<sema::layer> layer_;
    parent_report_map               parent_reports_;
    // Every module an analysis checked in full, which later roots only analyze where reached
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> checked_;
    // Those of std that were, but for their tests
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> untested_;
    bool                                                              library_tests_{true};
    // The parent's library roots whose unused names this session reported
    ankerl::unordered_dense::set<gsl::not_null<const mod::module_t*>> unused_reported_;
    // Boxed so a revision reads one while another module's are added
    lexed_token_map lexed_;
};

} // namespace ghoti::lsp
