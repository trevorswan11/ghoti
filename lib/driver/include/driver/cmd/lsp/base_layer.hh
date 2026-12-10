#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <string>
#include <thread>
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
#include "compiler/sema/astgen/astgen.hh"
#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/session.hh"
#include "driver/cmd/lsp/workspace_symbols.hh"
#include "support/stack_thread.hh"

namespace ghoti::lsp {

// `builtin` and every std module no edited file reaches, analyzed once, frozen, and then shared
class base_layer {
  public:
    // None when cancelled, when std can't be found, or when an edit reaches all of std
    [[nodiscard]] static auto
    build(const mod::overlay_loader&             files,
          mod::parse_cache&                      cache,
          std::ostream&                          error_stream,
          stdx::option<const std::atomic<bool>&> cancel = stdx::none,
          const stdx::rc<const analysis_config>& config = default_analysis_config())
        -> stdx::option<stdx::box<base_layer>>;

    base_layer(mod::overlay_loader             files,
               std::ostream&                   error_stream,
               mod::parse_cache&               cache,
               stdx::rc<const analysis_config> config) noexcept;
    ~base_layer() = default;
    MAKE_PINNED(base_layer);

    // Whether `files` gives every module here the text it was analyzed with, no more can join,
    // and `config` is what it was analyzed under
    [[nodiscard]] auto
    serves(mod::overlay_loader&                   files,
           const stdx::rc<const analysis_config>& config = default_analysis_config()) const -> bool;

    // A hash of what an analysis over this one must leave alone
    [[nodiscard]] auto digest() const -> u64 { return session_->digest(); }
    [[nodiscard]] auto holds(const std::filesystem::path& path) const -> bool {
        return workspace_index_.contains(path);
    }

    [[nodiscard]] auto session() noexcept -> analysis_session& { return *session_; }
    [[nodiscard]] auto workspace_index() const noexcept -> const workspace_map& {
        return workspace_index_;
    }
    [[nodiscard]] auto diagnostics() const noexcept -> const touched_modules& {
        return diagnostics_;
    }

  private:
    // A module with the stamp its file had on disk when it was read
    struct held_file {
        gsl::not_null<const mod::module_t*> module;
        stdx::option<mod::file_stamp>       stamp;
    };
    // Each std file left out for its unsaved edits, with its text on disk if it has any
    using edited_files =
        ankerl::unordered_dense::map<std::filesystem::path, stdx::option<std::string>>;

  private:
    // The std files of `lowered` whose text in the editor isn't what the disk holds
    [[nodiscard]] static auto edited_among(gsl::span<const sema::astgen::lowered_module> lowered,
                                           const mod::overlay_loader& files) -> edited_files;

    // The modules of `lowered` that neither are edited nor import one that is, however far
    [[nodiscard]] auto unedited_among(gsl::span<const sema::astgen::lowered_module> lowered,
                                      const edited_files&                           edited)
        -> std::vector<std::filesystem::path>;

    // Analyzes `lowered` with every module a root, freezes it and indexes what clients ask for
    [[nodiscard]] auto finish(std::vector<sema::astgen::lowered_module> lowered,
                              stdx::option<const std::atomic<bool>&>    cancel) -> bool;

  private:
    mod::overlay_loader             files_;
    stdx::rc<const analysis_config> config_;
    stdx::box<analysis_session>     session_;
    std::vector<held_file>      held_;
    edited_files                edited_;
    workspace_map               workspace_index_;
    touched_modules             diagnostics_;
};

using shared_base = stdx::option<stdx::rc<base_layer>>;

// The base layer analyses are built over, replaced when std's files change under it
class base_cache {
  public:
    // The base held, when it serves `files` under `config`
    [[nodiscard]] auto
    held(mod::overlay_loader&                   files,
         const stdx::rc<const analysis_config>& config = default_analysis_config()) const
        -> shared_base;

    // Replaces the base held with `built`, or with none when there can't be one
    auto hold(stdx::option<stdx::box<base_layer>> built) -> void;

    // The base serving `files`, built now when the one held doesn't. None when there can't be one
    [[nodiscard]] auto
    serving(mod::overlay_loader&                   files,
            mod::parse_cache&                      cache,
            std::ostream&                          error_stream,
            stdx::option<const std::atomic<bool>&> cancel = stdx::none,
            const stdx::rc<const analysis_config>& config = default_analysis_config())
        -> shared_base;

    // How many bases have been built, which a test reads
    [[nodiscard]] auto builds() const noexcept -> usize { return builds_; }

  private:
    shared_base held_;
    usize       builds_{0};
};

// Builds base layers on its own thread, so analyses run without one until it is ready
class base_builder {
  public:
    explicit base_builder(std::ostream& error_stream);
    ~base_builder();
    MAKE_PINNED(base_builder);

    // The base held, when it serves `files` under `config`
    [[nodiscard]] auto
    held(mod::overlay_loader&                   files,
         const stdx::rc<const analysis_config>& config = default_analysis_config()) -> shared_base;

    // Builds a base serving `files` under `config`, in place of any build asked for before
    auto want(const mod::overlay_loader&             files,
              const stdx::rc<const analysis_config>& config = default_analysis_config()) -> void;

    // Returns once no build is underway or asked for, which a test waits on
    auto wait_until_idle() -> void;

  private:
    auto run(const std::stop_token& stop) -> void;

  private:
    std::ostream&    error_stream_;
    mod::parse_cache parse_cache_; // The builder thread's alone

    std::mutex                        mutex_;
    std::condition_variable_any       wake_;
    std::condition_variable_any       idle_;
    base_cache                        bases_;
    stdx::option<mod::overlay_loader> wanted_;
    stdx::rc<const analysis_config>   wanted_config_{default_analysis_config()};
    bool                              building_{false};
    std::atomic<bool>                 stopping_{false};
    stack_thread thread_; // Last, so the thread stops before anything it uses is destroyed
};

} // namespace ghoti::lsp
