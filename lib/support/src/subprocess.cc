#include "support/subprocess.hh"

#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <ios>
#include <iostream>
#include <istream>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "ghoti/config.h"
#include "support/path_utils.hh"

#if GHOTI_WINDOWS
#    include <algorithm>
#    include <iterator>
#    include <ranges>
#    include <string_view>

#    define WIN32_LEAN_AND_MEAN
#    include <fileapi.h>
#    include <handleapi.h>
#    include <libloaderapi.h>
#    include <minwinbase.h>
#    include <minwindef.h>
#    include <namedpipeapi.h>
#    include <processenv.h>
#    include <processthreadsapi.h>
#    include <synchapi.h>
#    include <windows.h>
#    include <winerror.h>
#    include <winnt.h>

#    include <psapi.h>
#elif GHOTI_APPLE
#    include <libproc.h>
#    include <mach-o/dyld.h>
#    include <sys/resource.h>
#    include <sys/signal.h>
#elif GHOTI_LINUX
#    include <fstream>
#    include <signal.h>
#endif

#if !GHOTI_WINDOWS
#    include <algorithm>
#    include <csignal>
#    include <fcntl.h>
#    include <signal.h>
#    include <stdlib.h>
#    include <sys/wait.h>
#    include <thread>
#    include <unistd.h>

extern char** environ;
#endif

namespace ghoti {

auto quote_arg_windows(std::string_view arg) -> std::string {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string_view::npos) {
        return std::string{arg};
    }

    std::string out{"\""};
    usize       backslashes{0};
    for (const char c : arg) {
        if (c == '\\') {
            ++backslashes;
            continue;
        }
        if (c == '"') {
            out.append(backslashes * 2 + 1, '\\');
            backslashes = 0;
            out += '"';
            continue;
        }
        out.append(backslashes, '\\');
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}

auto self_exe_path() -> std::filesystem::path {
    using namespace stdx::size_literals;
    std::array<char, 1_KiB> buffer{};

#if GHOTI_WINDOWS
    static_assert(MAX_PATH < buffer.size(), "max path exceeds buffer size");
    ::GetModuleFileNameA(nullptr, buffer.data(), buffer.size());
#elif GHOTI_APPLE
    u32 size{sizeof(buffer)};
    ::_NSGetExecutablePath(buffer.data(), &size);
#else
    const auto len{::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1)};
    if (len != -1) { buffer[static_cast<usize>(len)] = '\0'; }
#endif

    return buffer.data();
}

namespace {

#if GHOTI_WINDOWS

// How many timeouts' worth of wall time a stalled (mostly idle) child gets
constexpr i64 STALL_GRACE_FACTOR{10};

struct cpu_times {
    std::chrono::milliseconds user;
    std::chrono::milliseconds kernel;
};

auto process_cpu_times(::HANDLE process) -> cpu_times {
    ::FILETIME created, exited, kernel, user;
    if (!::GetProcessTimes(process, &created, &exited, &kernel, &user)) { return {}; }
    const auto to_ms = [](::FILETIME t) {
        const auto ticks{(static_cast<u64>(t.dwHighDateTime) << 32) | t.dwLowDateTime};
        return std::chrono::milliseconds{static_cast<i64>(ticks / 10'000)}; // 100 ns ticks
    };
    return {to_ms(user), to_ms(kernel)};
}

// Waits until the child exits, has burned `timeout` of CPU time, or has had
// `STALL_GRACE_FACTOR` timeouts of wall time
auto wait_for_child(::HANDLE process, std::chrono::milliseconds timeout, bool no_timeout)
    -> ::DWORD {
    if (no_timeout) { return ::WaitForSingleObject(process, INFINITE); }
    const auto wall_limit{timeout * STALL_GRACE_FACTOR};
    auto       waited{std::chrono::milliseconds::zero()};
    while (true) {
        const auto slice{std::min(timeout, wall_limit - waited)};
        const auto result{::WaitForSingleObject(process, static_cast<::DWORD>(slice.count()))};
        if (result != WAIT_TIMEOUT) { return result; }
        waited += slice;
        const auto [user, kernel]{process_cpu_times(process)};
        if (user + kernel >= timeout || waited >= wall_limit) { return WAIT_TIMEOUT; }
    }
}

// Opens `log` for the child to inherit as its stdout and stderr
auto open_child_log(const std::filesystem::path& log) -> ::HANDLE {
    ::SECURITY_ATTRIBUTES sa;
    ::ZeroMemory(&sa, sizeof(sa));
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return ::CreateFileW(log.c_str(),
                         GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_DELETE,
                         &sa,
                         CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL,
                         nullptr);
}

// Opens `file` for the child to inherit as its stdin
auto open_child_stdin(const std::filesystem::path& file) -> ::HANDLE {
    ::SECURITY_ATTRIBUTES sa;
    ::ZeroMemory(&sa, sizeof(sa));
    sa.nLength        = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return ::CreateFileW(file.c_str(),
                         GENERIC_READ,
                         FILE_SHARE_READ,
                         &sa,
                         OPEN_EXISTING,
                         FILE_ATTRIBUTE_NORMAL,
                         nullptr);
}

// This process' environment block with `overrides` replacing or adding variables
auto environment_block(const std::vector<std::pair<std::string, std::string>>& overrides)
    -> std::string {
    const auto overridden{[&](std::string_view entry) {
        const auto name{stdx::string::substr(entry, 0, entry.find('=', 1))};
        return std::ranges::any_of(overrides, [&](const auto& o) {
            return std::ranges::equal(name, o.first, [](char a, char b) {
                return std::tolower(static_cast<u8>(a)) == std::tolower(static_cast<u8>(b));
            });
        });
    }};

    std::string block;
    auto*       strings{::GetEnvironmentStringsA()};
    for (const char* at{strings}; *at != '\0';) {
        const std::string_view entry{at};
        if (!overridden(entry)) {
            block += entry;
            block += '\0';
        }
        at += entry.size() + 1;
    }
    ::FreeEnvironmentStringsA(strings);
    for (const auto& [name, value] : overrides) {
        block += fmt::format("{}={}", name, value);
        block += '\0';
    }
    block += '\0';
    return block;
}

// Starts the child with `log` (and `input`, if valid) as its only inherited handles, so a spawn on
// another thread can't leak its own handles into this child
auto create_logged_process(std::string&           cmd_line,
                           ::HANDLE               log,
                           ::HANDLE               input,
                           char*                  environment,
                           ::PROCESS_INFORMATION& pi) -> bool {
    std::array<::HANDLE, 2> inherited{log, input};
    const bool              has_input{input != INVALID_HANDLE_VALUE};

    ::SIZE_T list_size{0};
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &list_size);
    std::string list_storage(list_size, '\0');
    auto*       list{reinterpret_cast<::LPPROC_THREAD_ATTRIBUTE_LIST>(list_storage.data())};
    if (!::InitializeProcThreadAttributeList(list, 1, 0, &list_size)) { return false; }
    const bool listed{::UpdateProcThreadAttribute(list,
                                                  0,
                                                  PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                  inherited.data(),
                                                  sizeof(::HANDLE) * (has_input ? 2 : 1),
                                                  nullptr,
                                                  nullptr) != FALSE};

    ::STARTUPINFOEXA si;
    ::ZeroMemory(&si, sizeof(si));
    si.StartupInfo.cb         = sizeof(si);
    si.StartupInfo.dwFlags    = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput  = has_input ? input : nullptr;
    si.StartupInfo.hStdOutput = log;
    si.StartupInfo.hStdError  = log;
    si.lpAttributeList        = list;
    const bool created{listed && ::CreateProcessA(nullptr,
                                                  cmd_line.data(),
                                                  nullptr,
                                                  nullptr,
                                                  TRUE,
                                                  EXTENDED_STARTUPINFO_PRESENT,
                                                  environment,
                                                  nullptr,
                                                  &si.StartupInfo,
                                                  &pi) != FALSE};
    ::DeleteProcThreadAttributeList(list);
    return created;
}

#endif

// `timeout = milliseconds::max()` means "wait forever"
auto spawn(const mock_argv&                           args,
           std::chrono::milliseconds                  timeout,
           stdx::option<const std::filesystem::path&> log,
           const child_setup&                         setup = {}) -> stdx::option<u32> {
    const bool no_timeout{timeout == std::chrono::milliseconds::max()};
#if GHOTI_WINDOWS
    auto cmd_line{quote_arg_windows(args[0])};
    for (const auto& arg : args | std::views::drop(1)) {
        if (!arg) { break; }
        fmt::format_to(std::back_inserter(cmd_line), " {}", quote_arg_windows(arg));
    }

    // I don't think you understand how much I hate working with the windows API
    ::PROCESS_INFORMATION pi;
    ::ZeroMemory(&pi, sizeof(pi));

    if (log) {
        const auto log_handle{open_child_log(*log)};
        if (log_handle == INVALID_HANDLE_VALUE) { return stdx::none; }
        const auto input{setup.stdin_file ? open_child_stdin(*setup.stdin_file)
                                          : INVALID_HANDLE_VALUE};
        if (setup.stdin_file && input == INVALID_HANDLE_VALUE) {
            ::CloseHandle(log_handle);
            return stdx::none;
        }
        auto       environment{setup.env.empty() ? std::string{} : environment_block(setup.env)};
        const bool created{create_logged_process(
            cmd_line, log_handle, input, setup.env.empty() ? nullptr : environment.data(), pi)};
        ::CloseHandle(log_handle);
        if (input != INVALID_HANDLE_VALUE) { ::CloseHandle(input); }
        if (!created) { return stdx::none; }
    } else {
        ::STARTUPINFOA si;
        ::ZeroMemory(&si, sizeof(si));
        si.cb = sizeof(si);
        if (!::CreateProcessA(
                nullptr, cmd_line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            return stdx::none;
        }
    }

    // A child that hasn't used its budget of CPU time is stalled, not looping, e.g. held by an
    // antivirus scan of the freshly linked exe, so it gets more time
    const auto wait_result{wait_for_child(pi.hProcess, timeout, no_timeout)};
    if (wait_result == WAIT_TIMEOUT) {
        const auto [user, kernel]{process_cpu_times(pi.hProcess)};
        fmt::println(std::cerr,
                     "spawn_child: killed `{}` for timing out (CPU: {} ms user, {} ms kernel)",
                     args[0],
                     user.count(),
                     kernel.count());
        ::TerminateProcess(pi.hProcess, spawn_child_timeout_exit_code);
        ::WaitForSingleObject(pi.hProcess, INFINITE);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(pi.hThread);
        return spawn_child_timeout_exit_code;
    }

    ::DWORD exit_code;
    ::GetExitCodeProcess(pi.hProcess, &exit_code);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);
    return static_cast<u32>(exit_code);
#else
    // Close-on-exec keeps a concurrent spawn's child from inheriting this log; dup2 clears it
    i32 log_fd{-1};
    if (log) {
        log_fd = ::open(log->c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (log_fd < 0) { return stdx::none; }
    }
    i32 input_fd{-1};
    if (setup.stdin_file) {
        input_fd = ::open(setup.stdin_file->c_str(), O_RDONLY | O_CLOEXEC);
        if (input_fd < 0) {
            if (log_fd >= 0) { ::close(log_fd); }
            return stdx::none;
        }
    }
    const auto close_fds{[&] {
        if (log_fd >= 0) { ::close(log_fd); }
        if (input_fd >= 0) { ::close(input_fd); }
    }};

    // Built before forking, since a child of a threaded process can't safely allocate
    std::vector<std::string> env_storage;
    std::vector<char*>       envp;
    if (!setup.env.empty()) {
        for (char** at{environ}; *at != nullptr; ++at) {
            const std::string_view entry{*at};
            const auto             name{stdx::string::substr(entry, 0, entry.find('='))};
            if (std::ranges::none_of(setup.env, [&](const auto& o) { return o.first == name; })) {
                env_storage.emplace_back(entry);
            }
        }
        for (const auto& [name, value] : setup.env) {
            env_storage.emplace_back(fmt::format("{}={}", name, value));
        }
        for (auto& entry : env_storage) { envp.emplace_back(entry.data()); }
        envp.emplace_back(nullptr);
    }

    const auto pid{::fork()};
    if (pid < 0) {
        close_fds();
        return stdx::none;
    }

    if (pid == 0) {
        // Child
        if (log_fd >= 0) {
            ::dup2(log_fd, STDOUT_FILENO);
            ::dup2(log_fd, STDERR_FILENO);
        }
        if (input_fd >= 0) { ::dup2(input_fd, STDIN_FILENO); }
        if (!envp.empty()) { environ = envp.data(); }
        ::execvp(args[0], args.argv());
        std::_Exit(127); // execvp failed
    }
    close_fds();

    // Poll for exit rather than blocking on waitpid indefinitely to prevent stall on trap
    const auto now{std::chrono::steady_clock::now()};
    const auto deadline{no_timeout ? std::chrono::steady_clock::time_point::max() : now + timeout};

    i32 status{0};
    while (true) {
        using namespace std::chrono_literals;
        const auto reaped{::waitpid(pid, &status, WNOHANG)};
        if (reaped == pid) { break; }
        if (reaped < 0) { return stdx::none; }

        if (!no_timeout && std::chrono::steady_clock::now() >= deadline) {
            fmt::println(std::cerr, "spawn_child: killed `{}` for timing out", args[0]);
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0); // reap to avoid leaving a zombie
            return spawn_child_timeout_exit_code;
        }
        std::this_thread::sleep_for(5ms);
    }

    if (WIFEXITED(status)) { return static_cast<u32>(WEXITSTATUS(status)); }
    if (WIFSIGNALED(status)) { return static_cast<u32>(128 + WTERMSIG(status)); }
    return stdx::none;
#endif
}

} // namespace

auto spawn_child(const mock_argv& args, std::chrono::milliseconds timeout) -> stdx::option<u32> {
    return spawn(args, timeout, stdx::none);
}

auto spawn_child_logged(const mock_argv&             args,
                        const std::filesystem::path& log,
                        std::chrono::milliseconds    timeout) -> stdx::option<u32> {
    return spawn(args, timeout, log);
}

auto spawn_child_logged(const mock_argv&             args,
                        const std::filesystem::path& log,
                        std::chrono::milliseconds    timeout,
                        const child_setup&           setup) -> stdx::option<u32> {
    return spawn(args, timeout, log, setup);
}

auto ghoti_binary_path() -> std::filesystem::path {
    auto path{self_exe_path().parent_path().parent_path() / "bin" / "ghoti"};
#if GHOTI_WINDOWS
    path += ".exe";
#endif
    if (!path_utils::exists(path)) {
        auto fallback{std::filesystem::current_path() / "zig-out" / "bin" / "ghoti"};
#if GHOTI_WINDOWS
        fallback += ".exe";
#endif
        if (path_utils::exists(fallback)) { return fallback; }
    }
    return path;
}

namespace {

#if GHOTI_WINDOWS

// Adapts a Win32 pipe HANDLE to std::streambuf; unbuffered writes, small read-ahead buffer
class handle_streambuf final : public std::streambuf {
  public:
    explicit handle_streambuf(::HANDLE handle) noexcept : handle_{handle} {}

  protected:
    auto underflow() -> int_type override {
        ::DWORD read{0};
        if (!::ReadFile(
                handle_, buffer_.data(), static_cast<::DWORD>(buffer_.size()), &read, nullptr) ||
            read == 0) {
            return traits_type::eof();
        }
        setg(buffer_.data(), buffer_.data(), buffer_.data() + read);
        return traits_type::to_int_type(buffer_.front());
    }

    auto xsputn(const char_type* s, std::streamsize n) -> std::streamsize override {
        ::DWORD written{0};
        if (!::WriteFile(handle_, s, static_cast<::DWORD>(n), &written, nullptr)) { return 0; }
        return static_cast<std::streamsize>(written);
    }

    auto overflow(int_type ch) -> int_type override {
        if (ch == traits_type::eof()) { return traits_type::not_eof(ch); }
        const char_type c{traits_type::to_char_type(ch)};
        return xsputn(&c, 1) == 1 ? ch : traits_type::eof();
    }

  private:
    ::HANDLE                                handle_;
    std::array<char, stdx::sizes::kib(4UZ)> buffer_{};
};

#else

// Adapts a POSIX pipe fd to std::streambuf; unbuffered writes, small read-ahead buffer
class handle_streambuf final : public std::streambuf {
  public:
    explicit handle_streambuf(i32 fd) noexcept : fd_{fd} {}

  protected:
    auto underflow() -> int_type override {
        const auto read{::read(fd_, buffer_.data(), buffer_.size())};
        if (read <= 0) { return traits_type::eof(); }
        setg(buffer_.data(), buffer_.data(), buffer_.data() + read);
        return traits_type::to_int_type(buffer_.front());
    }

    auto xsputn(const char_type* s, std::streamsize n) -> std::streamsize override {
        const auto written{::write(fd_, s, static_cast<usize>(n))};
        return std::max(std::streamsize{0}, written);
    }

    auto overflow(int_type ch) -> int_type override {
        if (ch == traits_type::eof()) { return traits_type::not_eof(ch); }
        const char_type c{traits_type::to_char_type(ch)};
        return xsputn(&c, 1) == 1 ? ch : traits_type::eof();
    }

  private:
    i32                                     fd_;
    std::array<char, stdx::sizes::kib(4UZ)> buffer_{};
};

#endif

} // namespace

struct piped_process::impl {
#if GHOTI_WINDOWS
    ::HANDLE process;
    ::HANDLE thread;
    ::HANDLE stdin_write;
    ::HANDLE stdout_read;
    ::HANDLE stderr_read;
#else
    i32 pid;
    i32 stdin_write;
    i32 stdout_read;
    i32 stderr_read;
#endif
    handle_streambuf stdin_buf;
    handle_streambuf stdout_buf;
    handle_streambuf stderr_buf;
    std::ostream     stdin_stream;
    std::istream     stdout_stream;
    std::istream     stderr_stream;
    // Whether the process handle / pid has already been waited on
    bool reaped;
    // Whether the write end of the child's stdin is closed, which the child reads as its end
    bool stdin_closed{false};

    auto close_stdin() -> void {
        if (std::exchange(stdin_closed, true)) { return; }
        stdin_stream.flush();
#if GHOTI_WINDOWS
        ::CloseHandle(stdin_write);
#else
        ::close(stdin_write);
#endif
    }

#if GHOTI_WINDOWS
    impl(::HANDLE proc, ::HANDLE thr, ::HANDLE in_w, ::HANDLE out_r, ::HANDLE err_r)
        : process{proc}, thread{thr}, stdin_write{in_w}, stdout_read{out_r}, stderr_read{err_r},
          stdin_buf{stdin_write}, stdout_buf{stdout_read}, stderr_buf{stderr_read},
          stdin_stream{&stdin_buf}, stdout_stream{&stdout_buf}, stderr_stream{&stderr_buf},
          reaped{false} {}
#else
    impl(i32 child_pid, i32 in_w, i32 out_r, i32 err_r)
        : pid{child_pid}, stdin_write{in_w}, stdout_read{out_r}, stderr_read{err_r},
          stdin_buf{stdin_write}, stdout_buf{stdout_read}, stderr_buf{stderr_read},
          stdin_stream{&stdin_buf}, stdout_stream{&stdout_buf}, stderr_stream{&stderr_buf},
          reaped{false} {}
#endif
};

piped_process::~piped_process() {
    if (!impl_) { return; }
#if GHOTI_WINDOWS
    if (!impl_->reaped) {
        ::TerminateProcess(impl_->process, 1);
        ::CloseHandle(impl_->process);
        ::CloseHandle(impl_->thread);
        impl_->close_stdin();
    }
    ::CloseHandle(impl_->stdout_read);
    ::CloseHandle(impl_->stderr_read);
#else
    if (!impl_->reaped) {
        ::kill(impl_->pid, SIGKILL);
        i32 status;
        ::waitpid(impl_->pid, &status, 0);
        impl_->close_stdin();
    }
    ::close(impl_->stdout_read);
    ::close(impl_->stderr_read);
#endif
}

auto piped_process::is_running() const noexcept -> bool { return impl_ && !impl_->reaped; }
auto piped_process::stdin_stream() noexcept -> std::ostream& { return impl_->stdin_stream; }
auto piped_process::close_stdin() -> void {
    if (impl_) { impl_->close_stdin(); }
}
auto piped_process::stdout_stream() noexcept -> std::istream& { return impl_->stdout_stream; }
auto piped_process::stderr_stream() noexcept -> std::istream& { return impl_->stderr_stream; }

auto piped_process::peak_memory_bytes() const -> stdx::option<u64> {
    if (!is_running()) { return stdx::none; }
#if GHOTI_WINDOWS
    ::PROCESS_MEMORY_COUNTERS counters{};
    if (::K32GetProcessMemoryInfo(impl_->process, &counters, sizeof(counters)) == 0) {
        return stdx::none;
    }
    return u64{counters.PeakWorkingSetSize};
#elif GHOTI_APPLE
    ::rusage_info_v4 usage{};
    if (::proc_pid_rusage(impl_->pid, RUSAGE_INFO_V4, reinterpret_cast<::rusage_info_t*>(&usage)) !=
        0) {
        return stdx::none;
    }
    return u64{usage.ri_lifetime_max_phys_footprint};
#elif GHOTI_LINUX
    // `VmHWM:    123456 kB`
    constexpr std::string_view PEAK{"VmHWM:"};
    constexpr u64              KIB{1'024};
    std::ifstream              status{fmt::format("/proc/{}/status", impl_->pid)};
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with(PEAK)) { return std::stoull(line.substr(PEAK.size())) * KIB; }
    }
    return stdx::none;
#else
    return stdx::none;
#endif
}

auto piped_process::memory_bytes() const -> stdx::option<u64> {
    if (!is_running()) { return stdx::none; }
#if GHOTI_WINDOWS
    ::PROCESS_MEMORY_COUNTERS_EX counters{};
    if (::K32GetProcessMemoryInfo(impl_->process,
                                  reinterpret_cast<::PROCESS_MEMORY_COUNTERS*>(&counters),
                                  sizeof(counters)) == 0) {
        return stdx::none;
    }
    return u64{counters.PrivateUsage};
#elif GHOTI_APPLE
    ::rusage_info_v4 usage{};
    if (::proc_pid_rusage(impl_->pid, RUSAGE_INFO_V4, reinterpret_cast<::rusage_info_t*>(&usage)) !=
        0) {
        return stdx::none;
    }
    return u64{usage.ri_phys_footprint};
#elif GHOTI_LINUX
    // `VmRSS:    123456 kB`
    constexpr std::string_view RESIDENT{"VmRSS:"};
    constexpr u64              KIB{1'024};
    std::ifstream              status{fmt::format("/proc/{}/status", impl_->pid)};
    for (std::string line; std::getline(status, line);) {
        if (line.starts_with(RESIDENT)) { return std::stoull(line.substr(RESIDENT.size())) * KIB; }
    }
    return stdx::none;
#else
    return stdx::none;
#endif
}

#if GHOTI_WINDOWS

piped_process::piped_process(const mock_argv& args) {
    ::SECURITY_ATTRIBUTES sa;
    ::ZeroMemory(&sa, sizeof(sa));
    sa.nLength              = sizeof(sa);
    sa.bInheritHandle       = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    ::HANDLE stdin_read{nullptr}, stdin_write{nullptr};
    ::HANDLE stdout_read{nullptr}, stdout_write{nullptr};
    ::HANDLE stderr_read{nullptr}, stderr_write{nullptr};
    // Large enough that a message of a few megabytes doesn't trade the pipe back and forth
    constexpr ::DWORD PIPE_BYTES{1U << 20};
    ::CreatePipe(&stdin_read, &stdin_write, &sa, PIPE_BYTES);
    ::CreatePipe(&stdout_read, &stdout_write, &sa, PIPE_BYTES);
    ::CreatePipe(&stderr_read, &stderr_write, &sa, 0);

    // Only the child's ends should be inherited; keep our own ends out of the child's handle table
    ::SetHandleInformation(stdin_write, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stdout_read, HANDLE_FLAG_INHERIT, 0);
    ::SetHandleInformation(stderr_read, HANDLE_FLAG_INHERIT, 0);

    auto cmd_line{quote_arg_windows(args[0])};
    for (const auto& arg : args | std::views::drop(1)) {
        if (!arg) { break; }
        fmt::format_to(std::back_inserter(cmd_line), " {}", quote_arg_windows(arg));
    }

    ::STARTUPINFOA si;
    ::ZeroMemory(&si, sizeof(si));
    si.cb         = sizeof(si);
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = stdin_read;
    si.hStdOutput = stdout_write;
    si.hStdError  = stderr_write;

    ::PROCESS_INFORMATION pi;
    ::ZeroMemory(&pi, sizeof(pi));

    // A just-linked exe can be locked while antivirus scans it on first execution
    bool ok{false};
    for (i32 attempt{0}; attempt < 60 && !ok; ++attempt) {
        if (attempt > 0) { ::Sleep(200); }
        ok = ::CreateProcessA(
            nullptr, cmd_line.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    }

    // The child now has its own copies of these; the parent's copies would block EOF detection
    ::CloseHandle(stdin_read);
    ::CloseHandle(stdout_write);
    ::CloseHandle(stderr_write);

    if (!ok) {
        ::CloseHandle(stdin_write);
        ::CloseHandle(stdout_read);
        ::CloseHandle(stderr_read);
        return;
    }

    impl_ = stdx::make_box<impl>(pi.hProcess, pi.hThread, stdin_write, stdout_read, stderr_read);
}

auto piped_process::close_stdin_and_wait() -> stdx::option<u32> {
    if (!impl_ || impl_->reaped) { return stdx::none; }

    impl_->close_stdin();
    ::WaitForSingleObject(impl_->process, INFINITE);
    ::DWORD exit_code{0};
    ::GetExitCodeProcess(impl_->process, &exit_code);
    ::CloseHandle(impl_->process);
    ::CloseHandle(impl_->thread);
    impl_->reaped = true;
    return static_cast<u32>(exit_code);
}

#else

piped_process::piped_process(const mock_argv& args) {
    i32 in_pipe[2], out_pipe[2], err_pipe[2];
    if (::pipe(in_pipe) < 0 || ::pipe(out_pipe) < 0 || ::pipe(err_pipe) < 0) { return; }

    const auto pid{::fork()};
    if (pid < 0) { return; }

    if (pid == 0) {
        // Child
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(in_pipe[0]);
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        ::execvp(args[0], args.argv());
        std::_Exit(127); // execvp failed
    }

    // Parent
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    impl_ = stdx::make_box<impl>(static_cast<i32>(pid), in_pipe[1], out_pipe[0], err_pipe[0]);
}

auto piped_process::close_stdin_and_wait() -> stdx::option<u32> {
    if (!impl_ || impl_->reaped) { return stdx::none; }

    impl_->close_stdin();
    i32 status{0};
    if (::waitpid(impl_->pid, &status, 0) < 0) { return stdx::none; }
    impl_->reaped = true;

    if (WIFEXITED(status)) { return static_cast<u32>(WEXITSTATUS(status)); }
    if (WIFSIGNALED(status)) { return static_cast<u32>(128 + WTERMSIG(status)); }
    return stdx::none;
}

#endif

} // namespace ghoti
