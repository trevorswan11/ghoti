#pragma once

#include <functional>
#include <stop_token>

#include <stdx/types.hh>
#include <stdx/utility.hh>

namespace ghoti {

// The stack every analysis thread gets, as the `ghoti` executable's main thread has: compile-time
// evaluation recurses through the analyzer, and a platform's default thread stack is far smaller
inline constexpr usize ANALYSIS_STACK_SIZE{64UZ * 1'024 * 1'024};

// A `std::jthread` with a stack of a chosen size: it runs `body` with a stop token, and asks it to
// stop and joins it when destroyed
class stack_thread {
  public:
    explicit stack_thread(std::function<void(const std::stop_token&)> body,
                          usize stack_size = ANALYSIS_STACK_SIZE);
    ~stack_thread();
    MAKE_PINNED(stack_thread);

    auto request_stop() noexcept -> bool { return stop_.request_stop(); }

    // Runs the body on the new thread, which the platform's thread entry calls
    auto run() -> void;

  private:
    std::function<void(const std::stop_token&)> body_;
    std::stop_source                            stop_;
    void*                                       handle_{nullptr};
};

} // namespace ghoti
