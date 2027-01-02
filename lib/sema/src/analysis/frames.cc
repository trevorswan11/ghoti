#include "frames.hh"

#include <algorithm>
#include <stop_token>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "drops.hh"
#include "generators.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/comptime.hh"
#include "sema/analysis/continuation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/stack_thread.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"

namespace ghoti::sema::analysis {

compilation::~compilation() {
    comp::frames{*this}.tear_down_frames();
    // Each thread is joined as its continuation goes
    continuations_.clear();
}

auto comp::frames::tear_down_frames() -> void {
    for (auto& frame : c_.continuations_) {
        if (frame->at != continuation::state::SUSPENDED) { continue; }
        frame->request    = resume_request{.tear_down = true};
        frame->at         = continuation::state::RUNNING;
        c_.running_frame_ = static_cast<u32>(&frame - c_.continuations_.data());
        frame->to_frame.release();
        frame->to_resumer.acquire();
    }
    // Each ends finished, so a value still holding its id resumes it to nothing
    c_.running_frame_ = stdx::none;
}

auto compilation::make_frame(instance&              fn,
                             std::vector<ip::index> args,
                             const unit&            caller,
                             const source&          src) -> result<u32> {
    if (live_frames_ >= limits_.frames) {
        return report(caller,
                      src,
                      sema::error::COMPTIME_EVALUATION_FAILED,
                      fmt::format("More than {} generators and futures are live at compile time; "
                                  "finish some first, or raise it with `@setEvalFrameLimit`",
                                  limits_.frames));
    }
    ++live_frames_;
    const auto id{static_cast<u32>(continuations_.size())};
    continuations_.emplace_back(stdx::box<continuation>::make(fn, *fn.generator));
    auto& made{*continuations_.back()};
    made.args               = std::move(args);
    made.runtime_depth_base = runtime_depth_base_;
    return id;
}

auto comp::frames::owns_arguments(const continuation& frame, const unit& caller) -> result<bool> {
    analyzer at{c_, caller};
    return analysis::drops{at}.owns_arguments(*frame.fn);
}

auto comp::frames::resume_frame(u32            id,
                                resume_request request,
                                const unit&    caller,
                                const source&  src) -> result<operand> {
    auto& frame{*c_.continuations_[id]};
    switch (frame.at) {
    case continuation::state::RUNNING:
        return c_.report(caller,
                         src,
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         "A generator or future resumed itself while it was running");
    case continuation::state::FINISHED: {
        analyzer at{c_, caller};
        return analysis::generators{at}.ended_frame(*frame.gen, src);
    }
    case continuation::state::FRESH:
        // One cancelled before its first resume stops at once
        if (request.cancelling && !TRY(owns_arguments(frame, caller))) {
            frame.at = continuation::state::FINISHED;
            frame.args.clear();
            --c_.live_frames_;
            analyzer at{c_, caller};
            return analysis::generators{at}.ended_frame(*frame.gen, src);
        }
        break;
    case continuation::state::SUSPENDED: break;
    }

    // The frame's open calls go back on the stack above the resumer's while it runs
    const auto base{c_.calls_.size()};
    c_.calls_.insert(c_.calls_.end(), frame.calls.begin(), frame.calls.end());
    frame.calls.clear();
    const auto outer_frame{std::exchange(c_.running_frame_, id)};
    const auto outer_depth{std::exchange(c_.runtime_depth_base_, frame.runtime_depth_base)};
    frame.request = request;
    // A body runs under its own limits, starting from its first resumer's
    const auto limits{c_.limits_};
    if (frame.at != continuation::state::FRESH) { c_.limits_ = frame.limits; }
    // An `async fn`'s body returns its output while it runs, as its runtime analysis has it
    auto* const returns{frame.fn->return_type.get()};
    if (frame.gen->kind == frame_kind::ASYNC) { frame.fn->return_type = frame.gen->yields; }

    auto started{true};
    if (frame.at == continuation::state::FRESH) {
        frame.at     = continuation::state::RUNNING;
        frame.thread = stack_thread::try_start([&c = c_, &frame, id](const std::stop_token&) {
#ifdef GHOTI_DEBUG
            stack_thread::name_current(fmt::format("ghoti-comptime-frame-{}", id));
#else
            DISCARD(id);
#endif
            {
                analyzer body{c, *frame.fn->owner, *frame.fn};
                body.enter_frame(*frame.gen, frame.request.context, frame.request.cancelling);
                const auto& at{frame.fn->owner->uir->src_of(frame.fn->func)};
                auto        output{body.eval_call(frame.args)};
                frame.handed =
                    analysis::generators{body}.finished_frame(*frame.gen, std::move(output), at);
            }
            comp::frames{c}.end_frame_allocs();
            frame.at = continuation::state::FINISHED;
            frame.to_resumer.release();
        });
        started = frame.thread != nullptr;
        if (!started) { frame.at = continuation::state::FRESH; }
    } else {
        frame.at = continuation::state::RUNNING;
        frame.to_frame.release();
    }
    if (started) { frame.to_resumer.acquire(); }
    frame.fn->return_type = returns;
    frame.limits          = c_.limits_;
    c_.limits_            = limits;
    // A finished frame's thread is done, so it's joined and the frame stops counting
    if (frame.at == continuation::state::FINISHED) {
        frame.thread.reset();
        frame.args.clear();
        --c_.live_frames_;
    }

    frame.calls.assign(c_.calls_.begin() + static_cast<isize>(base), c_.calls_.end());
    c_.calls_.erase(c_.calls_.begin() + static_cast<isize>(base), c_.calls_.end());
    c_.running_frame_      = outer_frame;
    c_.runtime_depth_base_ = outer_depth;
    if (!started) {
        return c_.report(caller,
                         src,
                         sema::error::COMPTIME_EVALUATION_FAILED,
                         fmt::format("No room for the stack of another generator or future, with "
                                     "{} live at compile time; finish some first",
                                     c_.live_frames_ - 1));
    }
    return frame.handed;
}

auto comp::frames::suspend_frame(const operand& value) -> resume_request {
    auto& frame{*c_.continuations_[*c_.running_frame_]};
    frame.handed = value;
    frame.at     = continuation::state::SUSPENDED;
    frame.to_resumer.release();
    frame.to_frame.acquire();
    return frame.request;
}

auto comp::frames::end_frame_allocs() -> void {
    for (auto& alloc : c_.allocs_) {
        if (alloc.owner != c_.running_frame_ || alloc.lasting || alloc.serial == ENDED_ALLOC) {
            continue;
        }
        alloc = comptime_alloc{.type                = stdx::none,
                               .contents            = {},
                               .frame               = 0,
                               .runtime_depth       = 0,
                               .keeps_comptime_type = false,
                               .serial              = ENDED_ALLOC};
    }
}

auto comp::frames::holds_comptime_frame(ip::index value) -> bool {
    const auto& pool{c_.constants()};
    if (pool.is_type(value)) { return false; }
    const auto& data{pool.value_at(value).data};
    if (data.is<ip::frame_value>()) { return true; }
    if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        return std::ranges::any_of(agg->elements, [&](const stdx::option<ip::index>& e) {
            return e && holds_comptime_frame(*e);
        });
    }
    if (const auto un{data.as_opt<ip::union_value>()}) {
        return std::ranges::any_of(un->payload,
                                   [&](ip::index e) { return holds_comptime_frame(e); });
    }
    return false;
}

} // namespace ghoti::sema::analysis
