#pragma once

#include <stdx/types.hh>

#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/continuation.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/ip/index.hh"

namespace ghoti::sema::analysis {

namespace comp {

class frames {
  public:
    explicit frames(compilation& c) noexcept : c_{c} {}

    // Runs frame `id` to its next suspension, giving what it handed back
    [[nodiscard]] auto
    resume_frame(u32 id, resume_request request, const unit& caller, const source& src)
        -> result<operand>;
    // Suspends the frame running now, handing back `value`, and gives what resumes it
    [[nodiscard]] auto suspend_frame(operand value) -> resume_request;
    // Whether `value` holds a compile-time frame, which never reaches runtime
    [[nodiscard]] auto holds_comptime_frame(ip::index value) -> bool;
    // Ends every compile-time frame still suspended, once nothing can resume it
    auto tear_down_frames() -> void;

  private:
    // Ends what the frame running now allocated, once its body has ended
    auto end_frame_allocs() -> void;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
