#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

#include "support/stack_thread.hh"
#include <stdx/utility.hh>

namespace ghoti::lsp {

// Runs jobs on its own thread through a queue
class request_pool {
  public:
    using job = std::function<void()>;

  public:
    request_pool();
    ~request_pool();
    MAKE_PINNED(request_pool);

    auto submit(job work) -> void;

  private:
    auto run(const std::stop_token& stop) -> void;

  private:
    std::mutex                  mutex_;
    std::condition_variable_any wake_;
    std::deque<job>             jobs_;
    stack_thread thread_; // Last, so the thread stops before anything it uses is destroyed
};

} // namespace ghoti::lsp
