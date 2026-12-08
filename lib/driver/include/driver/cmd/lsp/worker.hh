#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <thread>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/utility.hh>

#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/base_layer.hh"
#include "driver/cmd/lsp/snapshot.hh"

namespace ghoti::lsp {

// Builds analyses on its own thread, one at a time, always of the newest inputs it was given. An
// analysis of just the open documents comes first when the workspace has other roots.
//
// Owns the parse cache its analyses share, which no other thread touches
class analysis_worker {
  public:
    // Called on the worker thread with each analysis that ran to completion
    using finished_callback = std::function<void(stdx::rc<analysis_snapshot>)>;

  public:
    analysis_worker(std::ostream& error_stream, finished_callback on_finished);
    ~analysis_worker();
    MAKE_PINNED(analysis_worker);

    // Analyzes `inputs` next, abandoning whatever older analysis is underway or waiting
    auto schedule(analysis_inputs inputs) -> void;

    // Abandons whatever analysis is underway or waiting, since newer inputs are coming
    auto cancel() -> void;

    // Lets go of an analysis no longer installed on this thread
    auto retire(stdx::rc<analysis_snapshot> snapshot) -> void;

  private:
    auto run(const std::stop_token& stop) -> void;

    // Builds `inputs` over the base when one serves them, asking for one if std was read without.
    // A complete analysis is kept, for the revisions that follow it
    [[nodiscard]] auto analyze(analysis_inputs inputs) -> stdx::rc<analysis_snapshot>;

    // `inputs` over the kept analysis, when all that changed since it is inside function bodies
    [[nodiscard]] auto revise(const analysis_inputs& inputs) -> stdx::rc<analysis_snapshot>;

    // Hands `snapshot` on, then checks a complete one against a fresh analysis of `inputs` when
    // `GHOTI_LSP_VERIFY_INCREMENTAL=1` asks, writing each difference to the error stream
    auto finish(stdx::rc<analysis_snapshot> snapshot, const stdx::option<analysis_inputs>& inputs)
        -> void;

  private:
    std::ostream&     error_stream_;
    finished_callback on_finished_;
    mod::parse_cache  parse_cache_;
    base_builder      bases_; // The std layer analyses go over once it is ready
    // False when `GHOTI_LSP_LAYERS=0` asks for every analysis to start from nothing
    bool layered_;
    // True when `GHOTI_LSP_VERIFY_INCREMENTAL=1` doubles the work to check each analysis
    bool verified_;
    // The last complete analysis, which later ones revise. The worker thread's alone
    stdx::rc<analysis_snapshot> kept_;
    // Whether the last revision analyzed any body again, so the kept analysis has fallen behind
    bool behind_{false};

    std::mutex                               mutex_;
    std::condition_variable_any              wake_;
    stdx::option<analysis_inputs>            next_;
    std::vector<stdx::rc<analysis_snapshot>> retired_;
    std::atomic<bool>                        cancel_{false};
    std::jthread thread_; // Last, so the thread stops before anything it uses is destroyed
};

} // namespace ghoti::lsp
