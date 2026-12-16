#include "driver/cmd/lsp/server_log.hh"

#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <spdlog/common.h>
#include <spdlog/logger.h>
#include <spdlog/pattern_formatter.h>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/ostream_sink.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

namespace {

[[nodiscard]] auto level_of(message_type type) -> spdlog::level::level_enum {
    switch (type) {
    case message_type::ERROR:   return spdlog::level::err;
    case message_type::WARNING: return spdlog::level::warn;
    case message_type::INFO:    return spdlog::level::info;
    case message_type::LOG:     return spdlog::level::debug;
    }
    return spdlog::level::debug;
}

// stderr and the log file when it opens
[[nodiscard]] auto logger_for(std::ostream&                              error_stream,
                              const stdx::option<std::filesystem::path>& file)
    -> stdx::rc<spdlog::logger> {
    std::vector<spdlog::sink_ptr> sinks{
        stdx::make_rc<spdlog::sinks::ostream_sink_mt>(error_stream, true)};
    if (file) {
        try {
            sinks.emplace_back(stdx::make_rc<spdlog::sinks::basic_file_sink_mt>(file->string()));
        } catch (const spdlog::spdlog_ex& ex) {
            error_stream << "lsp: can't open the log file: " << ex.what() << '\n';
        }
    }

    auto logger{stdx::make_rc<spdlog::logger>("ghoti-lsp", sinks.begin(), sinks.end())};
    // A plain newline, since stderr's text mode already makes it CRLF on Windows
    logger->set_formatter(stdx::make_nullable_box<spdlog::pattern_formatter>(
        "[%Y-%m-%d %H:%M:%S.%e] %l: %v", spdlog::pattern_time_type::local, "\n"));
    logger->set_level(spdlog::level::trace);
    logger->flush_on(spdlog::level::trace);
    return logger;
}

} // namespace

auto trace_level_of(std::string_view name) -> trace_level {
    if (name == "messages") { return trace_level::MESSAGES; }
    if (name == "verbose") { return trace_level::VERBOSE; }
    return trace_level::OFF;
}

auto logger_buffer::overflow(int_type ch) -> int_type {
    if (traits_type::eq_int_type(ch, traits_type::eof())) { return traits_type::not_eof(ch); }
    const char             text{traits_type::to_char_type(ch)};
    const std::scoped_lock lock{mutex_};
    take({&text, 1});
    return ch;
}

auto logger_buffer::xsputn(const char* text, std::streamsize count) -> std::streamsize {
    const std::scoped_lock lock{mutex_};
    take({text, static_cast<usize>(count)});
    return count;
}

auto logger_buffer::sync() -> int {
    const std::scoped_lock lock{mutex_};
    if (!pending_.empty()) { emit(); }
    return 0;
}

auto logger_buffer::take(std::string_view text) -> void {
    for (auto end{text.find('\n')}; end != std::string_view::npos; end = text.find('\n')) {
        pending_ += stdx::string::substr(text, 0, end);
        emit();
        text.remove_prefix(end + 1);
    }
    pending_ += text;
}

auto logger_buffer::emit() -> void {
    logger_.error(pending_);
    pending_.clear();
}

server_log::server_log(std::ostream& error_stream, const stdx::option<std::filesystem::path>& file)
    : logger_{logger_for(error_stream, file)}, buffer_{*logger_}, stream_{&buffer_} {}

auto server_log::log(message_type type, std::string_view text) -> void {
    logger_->log(level_of(type), text);

    if (type == message_type::ERROR || type == message_type::WARNING) {
        write_message(std::cout,
                      json{{"jsonrpc", "2.0"},
                           {"method", "window/logMessage"},
                           {"params", {{"type", static_cast<i32>(type)}, {"message", text}}}});
        return;
    }
    if (trace_ == trace_level::OFF) { return; }
    write_message(
        std::cout,
        json{{"jsonrpc", "2.0"}, {"method", "$/logTrace"}, {"params", {{"message", text}}}});
}

auto server_log::show(message_type type, std::string_view text) -> void {
    log(type, text);
    write_message(std::cout,
                  json{{"jsonrpc", "2.0"},
                       {"method", "window/showMessage"},
                       {"params", {{"type", static_cast<i32>(type)}, {"message", text}}}});
}

} // namespace ghoti::lsp
