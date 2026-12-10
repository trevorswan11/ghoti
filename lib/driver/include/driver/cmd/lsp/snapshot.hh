#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>
#include <ostream>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/module/module.hh"
#include "compiler/module/overlay_loader.hh"
#include "compiler/module/parse_cache.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/sema/context.hh"
#include "driver/cmd/lsp/base_layer.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/references.hh"
#include "driver/cmd/lsp/relations.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"
#include "support/source_file.hh"

namespace ghoti::lsp {

// What one analysis reads, frozen at an editor revision so it can run on another thread
struct analysis_inputs {
    u64                                revision{0};
    mod::overlay_loader                files;
    std::vector<std::filesystem::path> roots;
    // The roots open in the editor, which an analysis of only them answers for sooner
    std::vector<std::filesystem::path> open_roots{};
    // Whether `roots` is every known root, rather than the open ones alone
    bool complete{true};
    // What the analysis is configured with
    stdx::rc<const analysis_config> config{default_analysis_config()};

    // Just the open roots, when there are others that analysis would leave out
    [[nodiscard]] auto open_only() const -> stdx::option<analysis_inputs>;
};

// A finished analysis of one revision, which queries read while the next one is built.
//
// Shares nothing mutable with any other snapshot, so one thread can read it while another builds
// the next from the same parse cache. Pinned, since its session refers to its own loader
class analysis_snapshot {
  public:
    // Analyzes every root in `inputs` over `base`, which must serve the inputs' files if given.
    // - Returns none one once `cancel` is set, since the analysis then stopped partway
    // - `keep` freezes a complete analysis, so that later revisions can be built over it
    [[nodiscard]] static auto build(analysis_inputs                        inputs,
                                    mod::parse_cache&                      cache,
                                    std::ostream&                          error_stream,
                                    stdx::option<const std::atomic<bool>&> cancel = stdx::none,
                                    shared_base                            base   = stdx::none,
                                    bool                                   keep   = false)
        -> stdx::option<stdx::box<analysis_snapshot>>;

    // Analyzes `inputs` over `under`, a kept analysis of the same roots, checking again only the
    // bodies of `changed` whose text differs. None when cancelled, or when more than bodies changed
    [[nodiscard]] static auto revise(analysis_inputs                        inputs,
                                     mod::parse_cache&                      cache,
                                     std::ostream&                          error_stream,
                                     stdx::option<const std::atomic<bool>&> cancel,
                                     stdx::rc<analysis_snapshot>            under,
                                     gsl::span<const std::filesystem::path> changed)
        -> stdx::option<stdx::box<analysis_snapshot>>;

    analysis_snapshot(u64                             revision,
                      bool                            complete,
                      mod::overlay_loader             files,
                      std::ostream&                   error_stream,
                      mod::parse_cache&               cache,
                      shared_base                     base,
                      stdx::rc<const analysis_config> config) noexcept;
    analysis_snapshot(u64                         revision,
                      mod::overlay_loader         files,
                      std::ostream&               error_stream,
                      mod::parse_cache&           cache,
                      stdx::rc<analysis_snapshot> under) noexcept;
    ~analysis_snapshot() = default;
    MAKE_PINNED(analysis_snapshot);

    [[nodiscard]] auto revision() const noexcept -> u64 { return revision_; }
    // True if all roots were analyzed (not just open); needed for full refs and cleared diags
    [[nodiscard]] auto complete() const noexcept -> bool { return complete_; }
    // The frozen layer this analysis was built over, if it was built over one
    [[nodiscard]] auto base() const noexcept -> const shared_base& { return base_; }
    // Whether the analysis read std, which a base would then save the next one from doing
    [[nodiscard]] auto reached_std() const -> bool;
    // Whether the analysis was kept and frozen, so that revisions can be built over it
    [[nodiscard]] auto is_kept() const noexcept -> bool { return session_->is_frozen(); }
    // A hash of what a revision over this kept analysis must leave alone
    [[nodiscard]] auto digest() const -> u64 { return session_->digest(); }
    // The kept analysis this one revises, if it is a revision
    [[nodiscard]] auto under() const noexcept -> const stdx::rc<analysis_snapshot>& {
        return under_;
    }
    // The files of this kept analysis whose text `inputs` changed.
    // None when the two can't be compared: other roots, or a base that no longer serves
    [[nodiscard]] auto changed_since(analysis_inputs& inputs) const
        -> stdx::option<std::vector<std::filesystem::path>>;

    // The analyzed module for `path`, if any root reached it
    [[nodiscard]] auto module_of(const std::filesystem::path& path) -> stdx::option<mod::module_t&>;

    [[nodiscard]] auto manager() -> const mod::module_manager& { return session_->get_manager(); }
    // The analysis's types, which name the declared ones
    [[nodiscard]] auto ctx() -> const sema::context& { return session_->get_ctx(); }

    // The source `path` had in this revision, which every location in it is measured against
    [[nodiscard]] auto source_of(const std::filesystem::path& path)
        -> stdx::option<const source_file&>;

    // Every definition's uses, found on the first request that needs them
    [[nodiscard]] auto references() -> const reference_index&;
    // What every `impl` block implements and for which type, found the same way
    [[nodiscard]] auto relations() -> const relation_index&;

    // Top-level symbols of every reached module whose name contains `query`, case-insensitively
    [[nodiscard]] auto workspace_symbols(std::string_view query) -> json;

    [[nodiscard]] auto workspace_index() const noexcept -> const workspace_map& {
        return workspace_index_;
    }

    // Each reached module's diagnostics
    [[nodiscard]] auto diagnostics() const noexcept -> const touched_modules& {
        return diagnostics_;
    }

  private:
    // A module with the stamp its file had on disk when it was read, if the disk was read
    struct held_file {
        gsl::not_null<const mod::module_t*> module;
        stdx::option<mod::file_stamp>       stamp;
    };

  private:
    // Takes on the base's symbols and diagnostics, so the snapshot answers for every module
    auto adopt_base(const source_text_lookup& lookup) -> void;

    // Notes each of the session's files as it was read, for `changed_since`
    auto hold_files(gsl::span<const std::filesystem::path> roots) -> void;

  private:
    u64                                revision_;
    bool                               complete_;
    mod::overlay_loader                files_;
    stdx::rc<const analysis_config>    config_;
    shared_base                        base_;  // Before the session, which is built over it
    stdx::rc<analysis_snapshot>        under_; // Before the session, which is built over it
    std::vector<held_file>             held_;
    std::vector<std::filesystem::path> roots_;
    stdx::box<analysis_session>        session_;
    workspace_map                      workspace_index_;
    touched_modules                    diagnostics_;
    std::once_flag                     references_found_;
    stdx::option<reference_index>      references_;
    std::once_flag                     relations_found_;
    stdx::option<relation_index>       relations_;
};

} // namespace ghoti::lsp
