#include "driver/cmd/lsp/request_pool.hh"

#include <mutex>
#include <stop_token>
#include <utility>

#include <stdx/profiler.hh>

namespace ghoti::lsp {

request_pool::request_pool() : thread_{[this](const std::stop_token& stop) { run(stop); }} {}

request_pool::~request_pool() { thread_.request_stop(); }

auto request_pool::submit(job work) -> void {
    {
        const std::scoped_lock lock{mutex_};
        jobs_.emplace_back(std::move(work));
    }
    wake_.notify_one();
}

auto request_pool::run(const std::stop_token& stop) -> void {
    while (true) {
        job next;
        {
            std::unique_lock lock{mutex_};
            if (!wake_.wait(lock, stop, [this] { return !jobs_.empty(); })) { return; }
            next = std::move(jobs_.front());
            jobs_.pop_front();
        }
        PROFILE_SCOPE("lsp: background request");
        next();
    }
}

} // namespace ghoti::lsp
