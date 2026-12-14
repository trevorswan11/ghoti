#pragma once

#include <string>
#include <vector>

#include <llvm/TargetParser/Triple.h>

namespace ghoti::translate_c {

struct system_headers {
    std::vector<std::string> dirs{};
    // Whether they are Visual Studio's, which are written for Microsoft's compiler
    bool microsoft{false};
};

// The directories the host's C library and SDK headers are in, for a target this machine builds
[[nodiscard]] auto host_system_includes(const llvm::Triple& target) -> system_headers;

} // namespace ghoti::translate_c
