#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/analysis_config.hh"
#include "driver/cmd/lsp/inlay_hints.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/workspace_scan.hh"

namespace ghoti::lsp {

// Everything the editor can set, over the defaults `ghoti lsp`'s flags give
struct server_settings {
    stdx::rc<const analysis_config> analysis{default_analysis_config()};
    inlay_hint_kinds                inlay_hints{};
    std::vector<std::string>        workspace_excludes{DEFAULT_WORKSPACE_EXCLUDES};
    usize                           workspace_file_cap{DEFAULT_WORKSPACE_FILE_CAP};
    u16                             max_width{100};

    // `options` read over this, each key it leaves out keeping its value here, and a relative
    // path read from `root`
    [[nodiscard]] auto read(json_view options, const std::filesystem::path& root) const
        -> server_settings;
};

} // namespace ghoti::lsp
