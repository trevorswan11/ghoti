#include "driver/cmd/lsp/settings.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/mingw_runtime.hh"
#include "codegen/target.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/c_headers.hh"
#include "driver/cmd/lsp/inlay_hints.hh"
#include "driver/cmd/lsp/json.hh"
#include "sema/warnings.hh"
#include "support/file_cache.hh"

namespace ghoti::lsp {

namespace {

// `path` as written, or under `root` when it's relative
[[nodiscard]] auto resolved(const std::string& path, const std::filesystem::path& root)
    -> std::filesystem::path {
    const std::filesystem::path written{path};
    return written.has_root_path() || root.empty() ? written : root / written;
}

// The strings of an array, which is left as it was when the value isn't one
auto read_strings(json_view value, std::vector<std::string>& into) -> void {
    if (!value.is_array()) { return; }
    into.clear();
    for (const auto entry : value) {
        if (auto text{entry.get_as_opt<std::string>()}) { into.push_back(std::move(*text)); }
    }
}

// `{ "includeDirs": [], "systemIncludeDirs": [], "defines": [], "undefines": [], "std": "c11" }`
auto read_c_headers(json_view value, const std::filesystem::path& root, cmd::c_header_options& into)
    -> void {
    read_strings(value.member("includeDirs"), into.include_dirs);
    read_strings(value.member("systemIncludeDirs"), into.system_include_dirs);
    read_strings(value.member("defines"), into.defines);
    read_strings(value.member("undefines"), into.undefines);
    for (auto* dirs : {&into.include_dirs, &into.system_include_dirs}) {
        for (auto& dir : *dirs) { dir = resolved(dir, root).string(); }
    }
    if (const auto standard{value.member("std").get_as_opt<std::string>()}) {
        into.standard = standard->empty() ? cmd::c_header_options{}.standard : *standard;
    }
    if (const auto without{value.member("noSystemIncludes").get_as_opt<bool>()}) {
        into.no_system_includes = *without;
    }
}

// `{ "all": "error", "unused": "ignore" }`: `all` first, then each warning it names
[[nodiscard]] auto warning_levels_of(json_view value) -> sema::warning_levels {
    sema::warning_levels levels;
    const auto           level_of{[](json_view written) {
        const auto text{written.get_as_opt<std::string>()};
        return text ? sema::parse_warning_level(*text) : stdx::none;
    }};
    if (const auto level{level_of(value.member(sema::ALL_WARNINGS))}) {
        DISCARD(levels.set(sema::ALL_WARNINGS, *level));
    }
    for (const auto& [name, written] : value.items()) {
        if (name == sema::ALL_WARNINGS) { continue; }
        if (const auto level{level_of(written)}) { DISCARD(levels.set(name, *level)); }
    }
    return levels;
}

// `{ "name": "path" }`, or `["name,path"]` as `-m` writes them
[[nodiscard]] auto modules_of(json_view value, const std::filesystem::path& root)
    -> std::vector<cmd::build::module_binding> {
    std::vector<cmd::build::module_binding> modules;
    if (value.is_object()) {
        for (const auto& [name, path] : value.items()) {
            if (const auto text{path.get_as_opt<std::string>()}) {
                modules.push_back({.name = std::string{name}, .path = resolved(*text, root)});
            }
        }
    } else if (value.is_array()) {
        for (const auto entry : value) {
            const auto text{entry.get_as_opt<std::string>()};
            auto       binding{text ? cmd::build::parse_module_binding(*text) : stdx::none};
            if (!binding) { continue; }
            binding->path = resolved(binding->path.string(), root);
            modules.push_back(std::move(*binding));
        }
    }
    return modules;
}

} // namespace

auto server_settings::read(json_view options, const std::filesystem::path& root) const
    -> server_settings {
    auto out{*this};
    if (!options.is_object()) { return out; }

    auto config{*analysis};
    if (const auto target{options.member("target").get_as_opt<std::string>()}) {
        // A target nothing can build for is left as it was, like a mode nothing knows
        if (target->empty()) {
            config.target = stdx::none;
        } else if (!codegen::unsupported_target(*target)) {
            config.target = *target;
        }
    }
    if (const auto cpu{options.member("cpu").get_as_opt<std::string>()}) {
        config.cpu = cpu->empty() ? "generic" : *cpu;
    }
    if (const auto mode{options.member("mode").get_as_opt<std::string>()}) {
        config.mode = cmd::build::parse_optimize_mode(*mode).value_or(config.mode);
    }
    if (options.contains("modules")) {
        config.modules = modules_of(options.member("modules"), root);
    }
    if (const auto std_path{options.member("stdPath").get_as_opt<std::string>()}) {
        config.std_path = std_path->empty()
                              ? stdx::none
                              : stdx::option<std::filesystem::path>{resolved(*std_path, root)};
    }
    if (const auto warnings{options.member("warnings")}; warnings.is_object()) {
        config.warnings = warning_levels_of(warnings);
    }
    if (const auto c{options.member("c")}; c.is_object()) {
        read_c_headers(c, root, config.c_headers);
    }
    // A workspace keeps its translated headers in its own cache folder, as a build of it does
    if (!root.empty()) { config.cache_dir = file_cache::local_dir(root); }
    if (const auto steps{options.member("comptimeStepLimit").get_as_opt<u64>()}) {
        config.comptime_step_limit = *steps == 0 ? stdx::none : stdx::option<u64>{steps};
    }
    if (const auto runtime{options.member("cRuntime").get_as_opt<std::string>()}) {
        config.c_runtime = codegen::parse_c_runtime(*runtime);
    }
    if (const auto seed{options.member("comptimeSeed").get_as_opt<u64>()}) {
        config.comptime_seed = seed;
    }
    if (const auto bytes{options.member("comptimeHeapLimit").get_as_opt<u64>()}) {
        config.comptime_heap_limit = *bytes == 0 ? stdx::none : stdx::option<u64>{bytes};
    }
    // An unchanged configuration keeps its object, so what was built for it stays usable
    if (!(config == *analysis)) { out.analysis = stdx::make_rc<const analysis_config>(config); }

    read_strings(options.member("features"), out.features);
    out.default_features = options.value("defaultFeatures", default_features);
    out.inlay_hints      = inlay_hint_kinds::from(options.member("inlayHints"), inlay_hints);
    const auto workspace{options.member("workspace")};
    if (const auto excludes{workspace.member("exclude")}; excludes.is_array()) {
        out.workspace_excludes.clear();
        for (const auto entry : excludes) {
            if (auto text{entry.get_as_opt<std::string>()}) {
                out.workspace_excludes.push_back(std::move(*text));
            }
        }
    }
    out.workspace_file_cap = workspace.value("fileCap", workspace_file_cap);
    const auto width{options.member("format").value("maxWidth", i64{max_width})};
    out.max_width = static_cast<u16>(std::clamp<i64>(width, 20, 1'000));
    if (const auto seconds{options.member("analysisTimeoutSeconds").get_as_opt<u64>()}) {
        out.analysis_timeout = std::chrono::seconds{*seconds};
    }
    return out;
}

} // namespace ghoti::lsp
