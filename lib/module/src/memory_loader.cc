#include "module/memory_loader.hh"

#include <filesystem>
#include <string>
#include <utility>

#include <fmt/format.h>
#include <stdx/assert.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "module/error.hh"
#include "module/stdlib.hh"
#include "support/path_utils.hh"

namespace ghoti::mod {

auto memory_loader::add(const std::filesystem::path& path, const std::string& content) -> void {
    PROFILE_FUNCTION();
    const auto normalized{normalize(path)};
    ASSERT(normalized);
    files_[*normalized] = content;
}

auto memory_loader::load(const std::filesystem::path& path)
    -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    auto normalized{normalize(path)};
    if (!normalized) { return make_mod_err(normalized.error()); }
    const auto it{files_.find(normalized->string())};
    if (it == files_.end()) {
        if (const auto core{find_core()}) {
            const auto relative{normalized->lexically_relative(core->parent_path())};
            if (!relative.empty() && *relative.begin() != ".." &&
                path_utils::is_file(*normalized)) {
                return path_utils::read_file(*normalized);
            }
        }
        return make_mod_err(
            fmt::format("Could not find path '{}' in virtual file system", path.string()),
            error::PATH_DOES_NOT_EXIST);
    }
    return it->second;
}

auto memory_loader::holds(const std::filesystem::path& path) -> bool {
    return files_.contains(path);
}

} // namespace ghoti::mod
