#pragma once

#include <filesystem>
#include <ios>
#include <mutex>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace spdlog { class logger; } // namespace spdlog

namespace ghoti::lsp {

// LSP's `MessageType`
enum class message_type : u8 {
    ERROR   = 1,
    WARNING = 2,
    INFO    = 3,
    LOG     = 4,
};

// How much of the server's own activity the client asked to see, by `trace` or `$/setTrace`
enum class trace_level : u8 {
    OFF,
    MESSAGES,
    VERBOSE,
};

[[nodiscard]] auto trace_level_of(std::string_view name) -> trace_level;

// Hands each line written to it to a logger as an error. This is thread-safe
class logger_buffer : public std::streambuf {
  public:
    explicit logger_buffer(spdlog::logger& logger) noexcept : logger_{logger} {}

  protected:
    auto overflow(int_type ch) -> int_type override;
    auto xsputn(const char* text, std::streamsize count) -> std::streamsize override;
    auto sync() -> int override;

  private:
    auto take(std::string_view text) -> void;
    auto emit() -> void;

  private:
    std::mutex      mutex_;
    spdlog::logger& logger_;
    std::string     pending_;
};

// Where the server says what it's doing
class server_log {
  public:
    server_log(std::ostream& error_stream, const stdx::option<std::filesystem::path>& file);

    // What the analyses write their own errors to, logged a line at a time
    [[nodiscard]] auto stream() noexcept -> std::ostream& { return stream_; }

    auto set_trace(trace_level level) noexcept -> void { trace_ = level; }

    // Writes `text` down, sending errors and warnings to the client as `window/logMessage` and
    // the rest as `$/logTrace` when it traces
    auto log(message_type type, std::string_view text) -> void;

    // Logs `text` and shows it to the user with `window/showMessage`
    auto show(message_type type, std::string_view text) -> void;

  private:
    stdx::rc<spdlog::logger> logger_;
    logger_buffer            buffer_;
    std::ostream             stream_;
    trace_level              trace_{trace_level::OFF};
};

} // namespace ghoti::lsp
