#include "driver/cmd/lsp/server_log.hh"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rpc.hh"

namespace ghoti::lsp {

namespace {

[[nodiscard]] auto label_of(message_type type) -> std::string_view {
    switch (type) {
    case message_type::ERROR:   return "error";
    case message_type::WARNING: return "warning";
    case message_type::INFO:    return "info";
    case message_type::LOG:     return "log";
    }
    return "log";
}

// stderr, and the log file when it opened
[[nodiscard]] auto targets_of(std::ostream& error_stream, std::ofstream& file)
    -> std::vector<std::streambuf*> {
    std::vector<std::streambuf*> targets{error_stream.rdbuf()};
    if (file.is_open()) { targets.push_back(file.rdbuf()); }
    return targets;
}

[[nodiscard]] auto opened(const stdx::option<std::filesystem::path>& path) -> std::ofstream {
    if (!path) { return {}; }
    return std::ofstream{*path, std::ios::app};
}

} // namespace

auto trace_level_of(std::string_view name) -> trace_level {
    if (name == "messages") { return trace_level::MESSAGES; }
    if (name == "verbose") { return trace_level::VERBOSE; }
    return trace_level::OFF;
}

auto tee_buffer::overflow(int_type ch) -> int_type {
    if (traits_type::eq_int_type(ch, traits_type::eof())) { return traits_type::not_eof(ch); }
    const std::scoped_lock lock{mutex_};
    for (auto* target : targets_) { target->sputc(traits_type::to_char_type(ch)); }
    return ch;
}

auto tee_buffer::xsputn(const char* text, std::streamsize count) -> std::streamsize {
    const std::scoped_lock lock{mutex_};
    for (auto* target : targets_) { target->sputn(text, count); }
    return count;
}

auto tee_buffer::sync() -> int {
    const std::scoped_lock lock{mutex_};
    for (auto* target : targets_) { target->pubsync(); }
    return 0;
}

server_log::server_log(std::ostream& error_stream, const stdx::option<std::filesystem::path>& file)
    : file_{opened(file)}, buffer_{targets_of(error_stream, file_)}, stream_{&buffer_} {}

auto server_log::log(message_type type, std::string_view text) -> void {
    const auto now{std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now())};
    stream_ << fmt::format("[{:%F %T}] {}: {}", now, label_of(type), text) << std::endl;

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
