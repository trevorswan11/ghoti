#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stop_token>
#include <thread>

#include <stdx/utility.hh>

namespace ghoti::lsp {

// Runs jobs on its own thread, one at a time in the order they came, so a slow request doesn't hold
// up the server loop. A job left waiting when the pool is destroyed doesn't run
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
    std::jthread thread_; // Last, so the thread stops before anything it uses is destroyed
};

} // namespace ghoti::lsp
