#include "driver/cmd/lsp/worker.hh"

#include <atomic>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <utility>

#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "driver/cmd/lsp/snapshot.hh"
#include "support/env.hh"

namespace ghoti::lsp {

analysis_worker::analysis_worker(std::ostream& error_stream, finished_callback on_finished)
    : error_stream_{error_stream}, on_finished_{std::move(on_finished)}, bases_{error_stream},
      layered_{get_env("GHOTI_LSP_LAYERS").value_or("1") != "0"},
      thread_{[this](const std::stop_token& stop) { run(stop); }} {}

analysis_worker::~analysis_worker() {
    // Stops the analysis underway at its next declaration instead of waiting for it to finish
    cancel_.store(true, std::memory_order_relaxed);
    thread_.request_stop();
}

auto analysis_worker::schedule(analysis_inputs inputs) -> void {
    PROFILE_FUNCTION();
    {
        const std::scoped_lock lock{mutex_};
        next_ = std::move(inputs);
        cancel_.store(true, std::memory_order_relaxed);
    }
    wake_.notify_one();
}

auto analysis_worker::cancel() -> void {
    PROFILE_FUNCTION();
    const std::scoped_lock lock{mutex_};
    next_ = stdx::none;
    cancel_.store(true, std::memory_order_relaxed);
}

auto analysis_worker::retire(stdx::rc<analysis_snapshot> snapshot) -> void {
    {
        const std::scoped_lock lock{mutex_};
        retired_.emplace_back(std::move(snapshot));
    }
    wake_.notify_one();
}

auto analysis_worker::run(const std::stop_token& stop) -> void {
    while (true) {
        stdx::option<analysis_inputs>            inputs;
        std::vector<stdx::rc<analysis_snapshot>> retired;
        {
            std::unique_lock lock{mutex_};
            if (!wake_.wait(lock, stop, [this] { return next_ || !retired_.empty(); })) { return; }
            retired = std::exchange(retired_, {});
            inputs  = std::exchange(next_, stdx::none);
            // Cleared under the lock, so a `schedule` or `cancel` from here on stops this analysis
            if (inputs) { cancel_.store(false, std::memory_order_relaxed); }
        }
        if (!retired.empty()) {
            PROFILE_SCOPE("lsp: drop retired snapshots");
            retired.clear();
        }
        if (!inputs) { continue; }

        // The open documents first, so their diagnostics don't wait on the rest of the workspace
        if (auto open{inputs->open_only()}) {
            auto partial{analyze(std::move(*open))};
            if (!partial) { continue; }
            on_finished_(std::move(*partial));
        }

        if (auto snapshot{analyze(std::move(*inputs))}) { on_finished_(std::move(*snapshot)); }
    }
}

auto analysis_worker::analyze(analysis_inputs inputs)
    -> stdx::option<stdx::box<analysis_snapshot>> {
    if (!layered_) {
        return analysis_snapshot::build(std::move(inputs), parse_cache_, error_stream_, &cancel_);
    }

    auto       files{inputs.files};
    const auto base{bases_.held(files)};
    auto       snapshot{
        analysis_snapshot::build(std::move(inputs), parse_cache_, error_stream_, &cancel_, base)};
    if (snapshot && !base && (*snapshot)->reached_std()) { bases_.want(files); }
    return snapshot;
}

} // namespace ghoti::lsp
