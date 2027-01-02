#pragma once

#include <functional>
#include <stop_token>
#include <string_view>

#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

namespace ghoti {

// Comptime recurses through the analyzer and a platform's default thread stack is far too small
// A 32-bit process has few addresses to reserve, and smaller frames
inline constexpr usize ANALYSIS_STACK_SIZE{stdx::sizes::mib(sizeof(void*) == 4 ? 32UZ : 64UZ)};

// A `std::jthread` with a stack of a chosen size
class stack_thread {
  public:
    explicit stack_thread(std::function<void(const std::stop_token&)> body,
                          usize stack_size = ANALYSIS_STACK_SIZE);
    // Null when the system has no room for another thread
    [[nodiscard]] static auto try_start(std::function<void(const std::stop_token&)> body,
                                        usize stack_size = ANALYSIS_STACK_SIZE)
        -> stdx::nullable_box<stack_thread>;
    ~stack_thread(); // std::jthread behavior, no crashing like stinky std::thread
    MAKE_PINNED(stack_thread);

    auto request_stop() noexcept -> bool { return stop_.request_stop(); }

    // Runs the body on the new thread, which the platform's thread entry calls
    auto run() -> void;

    // Names the calling thread for debuggers, cut to what the platform allows
    static auto name_current(std::string_view name) -> void;

  private:
    struct unstarted {};

    stack_thread(unstarted, std::function<void(const std::stop_token&)> body);

    [[nodiscard]] auto start(usize stack_size) -> bool;

  private:
    std::function<void(const std::stop_token&)> body_;
    std::stop_source                            stop_;
    void*                                       handle_{nullptr};
};

} // namespace ghoti
