#include "support/stack_thread.hh"

#include <algorithm>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ghoti/config.h"

#if GHOTI_WINDOWS
#    define WIN32_LEAN_AND_MEAN
#    include <handleapi.h>
#    include <processthreadsapi.h>
#    include <synchapi.h>
#    include <windows.h>
#else
#    include <pthread.h>
#endif

namespace ghoti {

namespace {

#if GHOTI_WINDOWS
// NOLINTNEXTLINE(google-runtime-int): the return type Windows gives a thread's entry point
auto __stdcall enter(void* self) -> unsigned long {
    auto& thread{*static_cast<stack_thread*>(self)};
    thread.run();
    return 0;
}
#else
auto enter(void* self) -> void* {
    auto& thread{*static_cast<stack_thread*>(self)};
    thread.run();
    return nullptr;
}
#endif

} // namespace

stack_thread::stack_thread(std::function<void(const std::stop_token&)> body, usize stack_size)
    : stack_thread{unstarted{}, std::move(body)} {
    const auto started{start(stack_size)};
    ASSERT(started, "a thread starts");
}

stack_thread::stack_thread(unstarted, std::function<void(const std::stop_token&)> body)
    : body_{std::move(body)} {}

auto stack_thread::try_start(std::function<void(const std::stop_token&)> body, usize stack_size)
    -> stdx::nullable_box<stack_thread> {
    stdx::nullable_box<stack_thread> thread{new stack_thread{unstarted{}, std::move(body)}};
    if (!thread->start(stack_size)) { thread.reset(); }
    return thread;
}

auto stack_thread::start(usize stack_size) -> bool {
#if GHOTI_WINDOWS
    handle_ =
        CreateThread(nullptr, stack_size, enter, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    auto thread{stdx::make_box<pthread_t>()};
    if (pthread_create(thread.get(), &attr, enter, this) == 0) { handle_ = thread.release(); }
    pthread_attr_destroy(&attr);
#endif
    return handle_ != nullptr;
}

stack_thread::~stack_thread() {
    if (handle_ == nullptr) { return; }
    stop_.request_stop();
#if GHOTI_WINDOWS
    WaitForSingleObject(handle_, INFINITE);
    CloseHandle(handle_);
#else
    const auto* thread{static_cast<pthread_t*>(handle_)};
    pthread_join(*thread, nullptr);
    delete thread;
#endif
}

auto stack_thread::run() -> void { body_(stop_.get_token()); }

auto stack_thread::name_current(std::string_view name) -> void {
#if GHOTI_WINDOWS
    const std::wstring wide(name.begin(), name.end());
    DISCARD(SetThreadDescription(GetCurrentThread(), wide.c_str()));
#elif GHOTI_APPLE
    const std::string owned{name};
    DISCARD(pthread_setname_np(owned.c_str()));
#else
    // Linux takes 15 bytes and the terminator
    const std::string owned{name.substr(0, std::min(name.size(), 15UZ))};
    DISCARD(pthread_setname_np(pthread_self(), owned.c_str()));
#endif
}

} // namespace ghoti
