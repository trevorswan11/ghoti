#pragma once

#include <filesystem>
#include <fstream>
#include <mutex>
#include <ostream>
#include <streambuf>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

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

// Hands every character to each buffer it holds, one writer at a time
class tee_buffer : public std::streambuf {
  public:
    explicit tee_buffer(std::vector<std::streambuf*> targets) : targets_{std::move(targets)} {}

  protected:
    auto overflow(int_type ch) -> int_type override;
    auto xsputn(const char* text, std::streamsize count) -> std::streamsize override;
    auto sync() -> int override;

  private:
    std::mutex                   mutex_;
    std::vector<std::streambuf*> targets_;
};

// Where the server says what it's doing: stderr and the log file, and the client as asked
class server_log {
  public:
    server_log(std::ostream& error_stream, const stdx::option<std::filesystem::path>& file);

    // What the analyses write their own errors to, stderr and the log file alike
    [[nodiscard]] auto stream() noexcept -> std::ostream& { return stream_; }

    auto set_trace(trace_level level) noexcept -> void { trace_ = level; }

    // Writes `text` down, sending errors and warnings to the client as `window/logMessage` and
    // the rest as `$/logTrace` when it traces
    auto log(message_type type, std::string_view text) -> void;

    // Logs `text` and shows it to the user with `window/showMessage`
    auto show(message_type type, std::string_view text) -> void;

  private:
    std::ofstream file_;
    tee_buffer    buffer_;
    std::ostream  stream_;
    trace_level   trace_{trace_level::OFF};
};

} // namespace ghoti::lsp
