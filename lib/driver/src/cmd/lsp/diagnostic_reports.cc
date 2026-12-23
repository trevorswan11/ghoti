#include "driver/cmd/lsp/diagnostic_reports.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"

namespace ghoti::lsp {

namespace {

// The id diagnostics go by, which is the same whenever they are
[[nodiscard]] auto id_of(json_view items) -> std::string {
    return fmt::format("{:016x}", string_utils::digest::of(items.dump()));
}

} // namespace

auto diagnostic_reports::record(std::string           key,
                                std::filesystem::path path,
                                json                  items,
                                stdx::option<i64>     version) -> bool {
    auto       id{id_of(items)};
    const auto held{reports_.find(key)};
    // A file never reported on has no diagnostics, so an empty first report changes nothing
    const bool changed{held == reports_.end() ? !items.empty() : held->second.id != id};
    reports_.insert_or_assign(std::move(key),
                              report{.path    = std::move(path),
                                     .items   = std::move(items),
                                     .id      = std::move(id),
                                     .version = version});
    return changed;
}

auto diagnostic_reports::document_report(const std::string&        key,
                                         stdx::option<std::string> previous) const -> json {
    const auto held{reports_.find(key)};
    const auto empty = json::array();
    const auto id{held == reports_.end() ? id_of(empty) : held->second.id};
    if (previous && *previous == id) { return {{"kind", "unchanged"}, {"resultId", id}}; }
    return {
        {"kind", "full"},
        {"resultId", id},
        {"items", held == reports_.end() ? empty : json{held->second.items.view()}},
    };
}

auto diagnostic_reports::items_of(const std::string& key) const -> json {
    const auto held{reports_.find(key)};
    return held == reports_.end() ? json::array() : json{held->second.items.view()};
}

auto diagnostic_reports::read(json_view previous_ids) -> id_map {
    id_map out;
    for (const auto previous : previous_ids) {
        const auto uri{previous.member("uri").get_as_opt<std::string>()};
        const auto value{previous.member("value").get_as_opt<std::string>()};
        if (uri && value) { out.insert_or_assign(*uri, *value); }
    }
    return out;
}

auto diagnostic_reports::entry_for(const report& held, stdx::option<std::string_view> previous)
    -> stdx::option<json> {
    // A file with no diagnostics and nothing to take back needs no report
    if (!previous && held.items.empty()) { return stdx::none; }
    json entry = {
        {"uri", path_utils::path_to_uri(held.path)},
        {"version", held.version ? json{*held.version} : json{}},
        {"resultId", held.id},
    };
    if (previous && *previous == held.id) {
        entry.set("kind", "unchanged");
    } else {
        entry.set("kind", "full");
        entry.set("items", json{held.items.view()});
    }
    return entry;
}

auto diagnostic_reports::workspace_report(json_view previous_ids) const -> json {
    const auto previous{read(previous_ids)};
    auto       items = json::array();
    for (const auto& [key, held] : reports_) {
        const auto before{previous.find(path_utils::path_to_uri(held.path))};
        const auto id{before == previous.end() ? stdx::option<std::string_view>{}
                                               : stdx::option<std::string_view>{before->second}};
        if (auto entry{entry_for(held, id)}) { items.push_back(std::move(*entry)); }
    }
    return {{"items", std::move(items)}};
}

auto diagnostic_reports::differs_from(json_view previous_ids) const -> bool {
    const auto previous{read(previous_ids)};
    return std::ranges::any_of(reports_, [&](const auto& report) {
        const auto& held{report.second};
        const auto  before{previous.find(path_utils::path_to_uri(held.path))};
        return before == previous.end() ? !held.items.empty() : before->second != held.id;
    });
}

} // namespace ghoti::lsp
