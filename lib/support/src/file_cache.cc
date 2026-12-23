#include "support/file_cache.hh"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <ios>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/string.hh>

#include "support/env.hh"
#include "support/path_utils.hh"

namespace ghoti::file_cache {

namespace {

// A hit marks its file used at most this often
constexpr std::chrono::hours USE_MARK_INTERVAL{24};
// Longer than anything takes to make, so a lock this old was left by a process that died
constexpr std::chrono::minutes ABANDONED_AFTER{2};

// Where the stamps of what a cached file was made from are kept
[[nodiscard]] auto sources_list(const std::filesystem::path& cached) -> std::filesystem::path {
    auto list{cached};
    list += ".sources";
    return list;
}

// The path a stamp line ends with, when the line is whole
[[nodiscard]] auto stamped_path(std::string_view line) -> stdx::option<std::string_view> {
    const auto size_end{line.find('|')};
    if (size_end == std::string_view::npos) { return stdx::none; }
    const auto time_end{line.find('|', size_end + 1)};
    if (time_end == std::string_view::npos) { return stdx::none; }
    return stdx::string::substr(line, time_end + 1);
}

// Calls `visit(line)` for each stamp stored with `cached`, stopping when it answers false
template <typename Visit>
auto each_stamp(const std::filesystem::path& cached, Visit&& visit) -> void {
    const auto listed{path_utils::read_file(sources_list(cached))};
    for (const auto line_range : std::views::split(std::string_view{listed}, '\n')) {
        const std::string_view line{line_range.begin(), line_range.end()};
        if (!line.empty() && !visit(line)) { return; }
    }
}

// Writes `to` through a file beside it, so nothing ever reads half of it
[[nodiscard]] auto write_atomically(const std::filesystem::path& to, auto&& write) -> bool {
    std::error_code ec;
    auto            partial{to};
    partial += fmt::format(".{:08x}.partial", std::random_device{}());
    write(partial, ec);
    if (!ec) { std::filesystem::rename(partial, to, ec); }
    if (ec) { std::filesystem::remove(partial, ec); }
    return !ec;
}

// The old list goes first and the new one last, so a file never sits beside a stale list
[[nodiscard]] auto store_with(const std::filesystem::path&           cached,
                              gsl::span<const std::filesystem::path> sources,
                              auto&&                                 write) -> bool {
    std::error_code ec;
    std::filesystem::create_directories(cached.parent_path(), ec);
    if (ec) { return false; }
    std::filesystem::remove(sources_list(cached), ec);
    if (ec) { return false; }
    if (!write_atomically(cached, write)) { return false; }
    return write_atomically(sources_list(cached),
                            [&](const std::filesystem::path& partial, std::error_code&) {
                                std::ofstream out{partial, std::ios::binary};
                                for (const auto& source : sources) {
                                    out << stamp_line(source) << '\n';
                                }
                            });
}

} // namespace

auto project_root(const std::filesystem::path& folder) -> std::filesystem::path {
    std::error_code ec;
    auto            start{std::filesystem::absolute(folder, ec)};
    for (auto dir{start}; !dir.empty(); dir = dir.parent_path()) {
        if (path_utils::is_file(dir / MANIFEST_NAME)) { return dir; }
        if (dir == dir.parent_path()) { break; }
    }
    return start;
}

auto local_dir(const std::filesystem::path&               folder,
               const stdx::option<std::filesystem::path>& chosen) -> std::filesystem::path {
    if (chosen) {
        std::error_code ec;
        return std::filesystem::absolute(*chosen, ec);
    }
    if (const auto set{get_env_path(std::string{LOCAL_DIR_ENV})}) { return *set; }
    return project_root(folder) / LOCAL_DIR_NAME;
}

auto prepare_local_dir(const std::filesystem::path& dir) -> bool {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) { return false; }
    const auto ignore{dir / ".gitignore"};
    if (!path_utils::is_file(ignore)) {
        std::ofstream out{ignore, std::ios::binary};
        out << "*\n";
    }
    return true;
}

auto stamp_line(const std::filesystem::path& file) -> std::string {
    std::error_code size_ec;
    std::error_code time_ec;
    const auto      size{std::filesystem::file_size(file, size_ec)};
    const auto stamp{std::filesystem::last_write_time(file, time_ec).time_since_epoch().count()};
    return fmt::format("{}|{}|{}", size_ec ? 0 : size, time_ec ? 0 : stamp, file.generic_string());
}

auto is_current(const std::filesystem::path& cached) -> bool {
    if (!path_utils::is_file(cached)) { return false; }
    bool any{false};
    bool current{true};
    each_stamp(cached, [&](std::string_view line) {
        const auto path{stamped_path(line)};
        current = path && stamp_line(*path) == line;
        any     = true;
        return current;
    });
    return any && current;
}

auto sources_of(const std::filesystem::path& cached) -> std::vector<std::filesystem::path> {
    std::vector<std::filesystem::path> sources;
    each_stamp(cached, [&](std::string_view line) {
        if (const auto path{stamped_path(line)}) { sources.emplace_back(*path); }
        return true;
    });
    return sources;
}

auto mark_used(const std::filesystem::path& cached) -> void {
    std::error_code ec;
    const auto      now{std::filesystem::file_time_type::clock::now()};
    if (now - std::filesystem::last_write_time(sources_list(cached), ec) < USE_MARK_INTERVAL) {
        return;
    }
    // Pruning goes by the list's time
    std::filesystem::last_write_time(sources_list(cached), now, ec);
}

auto store(const std::filesystem::path&           built,
           const std::filesystem::path&           cached,
           gsl::span<const std::filesystem::path> sources) -> bool {
    return store_with(
        cached, sources, [&](const std::filesystem::path& partial, std::error_code& failed) {
            std::filesystem::copy_file(
                built, partial, std::filesystem::copy_options::overwrite_existing, failed);
        });
}

auto store_text(std::string_view                       text,
                const std::filesystem::path&           cached,
                gsl::span<const std::filesystem::path> sources) -> bool {
    return store_with(
        cached, sources, [&](const std::filesystem::path& partial, std::error_code& failed) {
            std::ofstream out{partial, std::ios::binary};
            if (!(out << text)) { failed = std::make_error_code(std::errc::io_error); }
        });
}

auto prune_unused(const std::filesystem::path& dir, std::chrono::hours age) -> void {
    std::error_code                    ec;
    const auto                         now{std::filesystem::file_time_type::clock::now()};
    std::vector<std::filesystem::path> stale;
    for (auto it{std::filesystem::directory_iterator{dir, ec}};
         !ec && it != std::filesystem::directory_iterator{};
         it.increment(ec)) {
        if (it->path().extension() != ".sources") { continue; }
        std::error_code time_ec;
        if (now - it->last_write_time(time_ec) > age && !time_ec) {
            stale.emplace_back(it->path());
        }
    }
    for (const auto& list : stale) {
        auto cached{list};
        cached.replace_extension();
        std::filesystem::remove(cached, ec);
        std::filesystem::remove(list, ec);
    }
}

build_lock::build_lock(std::filesystem::path cached) : path_{std::move(cached)} {
    path_ += ".lock";
    std::error_code ec;
    std::filesystem::create_directories(path_.parent_path(), ec);
    const auto deadline{std::chrono::steady_clock::now() + ABANDONED_AFTER};
    while (!std::filesystem::create_directory(path_, ec)) {
        // Anything but the lock being taken leaves nothing to wait for
        if (ec) { return; }
        if (std::chrono::steady_clock::now() > deadline || abandoned()) {
            std::filesystem::remove(path_, ec);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{25});
    }
    held_ = true;
}

build_lock::~build_lock() {
    std::error_code ec;
    if (held_) { std::filesystem::remove(path_, ec); }
}

auto build_lock::abandoned() const -> bool {
    std::error_code ec;
    const auto      made{std::filesystem::last_write_time(path_, ec)};
    return !ec && std::filesystem::file_time_type::clock::now() - made > ABANDONED_AFTER;
}

} // namespace ghoti::file_cache
