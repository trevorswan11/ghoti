#include "support/stack_thread.hh"

#include <algorithm>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>

#include <stdx/assert.hh>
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
auto __stdcall start(void* self) -> unsigned long {
    auto& thread{*static_cast<stack_thread*>(self)};
    thread.run();
    return 0;
}
#else
auto start(void* self) -> void* {
    auto& thread{*static_cast<stack_thread*>(self)};
    thread.run();
    return nullptr;
}
#endif

} // namespace

stack_thread::stack_thread(std::function<void(const std::stop_token&)> body, usize stack_size)
    : body_{std::move(body)} {
#if GHOTI_WINDOWS
    handle_ =
        CreateThread(nullptr, stack_size, start, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    ASSERT(handle_ != nullptr, "a thread starts");
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_size);
    auto*      thread{new pthread_t{}};
    const auto made{pthread_create(thread, &attr, start, this)};
    pthread_attr_destroy(&attr);
    ASSERT(made == 0, "a thread starts");
    handle_ = static_cast<void*>(thread);
#endif
}

stack_thread::~stack_thread() {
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
