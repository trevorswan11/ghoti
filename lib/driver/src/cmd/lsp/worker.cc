#include "driver/cmd/lsp/worker.hh"

#include <atomic>
#include <chrono>
#include <mutex>
#include <ostream>
#include <stop_token>
#include <utility>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>

#include "compiler/module/parse_cache.hh"
#include "driver/cmd/lsp/snapshot.hh"
#include "driver/cmd/lsp/verify.hh"
#include "support/env.hh"

namespace ghoti::lsp {

namespace {

// How long after a revision with no edit the kept analysis is built again
constexpr std::chrono::seconds REFRESH_AFTER{2};

} // namespace

analysis_worker::analysis_worker(std::ostream& error_stream, finished_callback on_finished)
    : error_stream_{error_stream}, on_finished_{std::move(on_finished)}, bases_{error_stream},
      layered_{get_env("GHOTI_LSP_LAYERS").value_or("1") != "0"},
      verified_{get_env("GHOTI_LSP_VERIFY_INCREMENTAL").value_or("0") == "1"},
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
    // The inputs of a revision, analyzed in full once no edit has followed them for a while
    stdx::option<analysis_inputs> revised;
    while (true) {
        stdx::option<analysis_inputs>            inputs;
        std::vector<stdx::rc<analysis_snapshot>> retired;
        bool                                     refresh{false};
        {
            std::unique_lock lock{mutex_};
            const auto       ready{[this] { return next_ || !retired_.empty(); }};
            if (!revised) {
                if (!wake_.wait(lock, stop, ready)) { return; }
            } else if (!wake_.wait_for(lock, stop, REFRESH_AFTER, ready)) {
                if (stop.stop_requested()) { return; }
                refresh = true;
            }
            retired = std::exchange(retired_, {});
            inputs =
                refresh ? std::exchange(revised, stdx::none) : std::exchange(next_, stdx::none);
            // Cleared under the lock, so a `schedule` or `cancel` from here on stops this analysis
            if (inputs) { cancel_.store(false, std::memory_order_relaxed); }
        }
        if (!retired.empty()) {
            PROFILE_SCOPE("lsp: drop retired snapshots");
            retired.clear();
        }
        if (!inputs) { continue; }

        // The kept analysis catches up with the bodies revised over it
        if (refresh) {
            const auto asked{verified_ ? inputs : stdx::none};
            if (auto snapshot{analyze(std::move(*inputs))}) { finish(std::move(snapshot), asked); }
            continue;
        }

        if (auto quick{revise(*inputs)}) {
            finish(std::move(quick), inputs);
            revised = behind_ ? std::move(inputs) : stdx::none;
            continue;
        }
        revised.reset();
        if (cancel_.load(std::memory_order_relaxed)) { continue; }

        // The open documents first, so their diagnostics don't wait on the rest of the workspace
        if (auto open{inputs->open_only()}) {
            auto partial{analyze(std::move(*open))};
            if (!partial) { continue; }
            on_finished_(std::move(partial));
        }

        const auto asked{verified_ ? inputs : stdx::none};
        if (auto snapshot{analyze(std::move(*inputs))}) { finish(std::move(snapshot), asked); }
    }
}

auto analysis_worker::finish(stdx::rc<analysis_snapshot>          snapshot,
                             const stdx::option<analysis_inputs>& inputs) -> void {
    const auto built{snapshot};
    on_finished_(std::move(snapshot));
    if (!verified_ || !layered_ || !inputs || !built->complete()) { return; }

    // The same revision from nothing, which a newer edit abandons like any analysis
    PROFILE_SCOPE("lsp: verify against a fresh analysis");
    mod::parse_cache parses;
    const auto fresh{analysis_snapshot::build(auto{*inputs}, parses, error_stream_, &cancel_)};
    if (!fresh) { return; }
    for (const auto& difference : incremental_differences(*built, **fresh)) {
        error_stream_ << "lsp: incremental analysis differs from a fresh one: " << difference
                      << std::endl;
    }
}

auto analysis_worker::revise(const analysis_inputs& inputs) -> stdx::rc<analysis_snapshot> {
    if (!layered_ || !kept_ || !inputs.complete) { return nullptr; }
    auto       next{inputs};
    const auto changed{kept_->changed_since(next)};
    if (!changed) { return nullptr; }
    auto built{analysis_snapshot::revise(
        std::move(next), parse_cache_, error_stream_, &cancel_, kept_, *changed)};
    if (!built) { return nullptr; }
    behind_ = !changed->empty();
    return stdx::rc<analysis_snapshot>{built->release()};
}

auto analysis_worker::analyze(analysis_inputs inputs) -> stdx::rc<analysis_snapshot> {
    if (!layered_) {
        auto built{
            analysis_snapshot::build(std::move(inputs), parse_cache_, error_stream_, &cancel_)};
        return built ? stdx::rc<analysis_snapshot>{built->release()} : nullptr;
    }

    auto       files{inputs.files};
    const auto config{inputs.config};
    const auto base{bases_.held(files, config)};
    auto       built{analysis_snapshot::build(
        std::move(inputs), parse_cache_, error_stream_, &cancel_, base, true)};
    if (!built) { return nullptr; }
    stdx::rc<analysis_snapshot> snapshot{built->release()};
    if (!base && snapshot->reached_std()) { bases_.want(files, config); }
    if (snapshot->is_kept()) { kept_ = snapshot; }
    return snapshot;
}

} // namespace ghoti::lsp
