#pragma once

#include <filesystem>
#include <string>
#include <string_view>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/json.hh"

namespace ghoti::lsp {

// What each file's diagnostics are now, each under an id that changes only when they do
class diagnostic_reports {
  public:
    // Records `items` for the file at `key`, returning whether they differ from what it had
    auto record(std::string key, std::filesystem::path path, json items, stdx::option<i64> version)
        -> bool;

    // A `DocumentDiagnosticReport` for `key`, unchanged when `previous` is the id it has now
    [[nodiscard]] auto document_report(const std::string&        key,
                                       stdx::option<std::string> previous) const -> json;

    // The diagnostics `key` has now, none for a file never reported on
    [[nodiscard]] auto items_of(const std::string& key) const -> json;

    // A `WorkspaceDiagnosticReport` of every file, unchanged where `previous_ids` names its id
    [[nodiscard]] auto workspace_report(json_view previous_ids) const -> json;

    // Whether that report would tell a client holding `previous_ids` anything new
    [[nodiscard]] auto differs_from(json_view previous_ids) const -> bool;

  private:
    struct report {
        std::filesystem::path path;
        json                  items = json::array();
        std::string           id;
        stdx::option<i64>     version{}; // An open document's, as the analysis read it
    };

    using id_map = ankerl::unordered_dense::map<std::string, std::string>;

  private:
    // A file's report for a client whose id for it is `previous`, none when it has nothing to say
    [[nodiscard]] static auto entry_for(const report& held, stdx::option<std::string_view> previous)
        -> stdx::option<json>;
    [[nodiscard]] static auto read(json_view previous_ids) -> id_map;

  private:
    ankerl::unordered_dense::map<std::string, report> reports_;
};

} // namespace ghoti::lsp
