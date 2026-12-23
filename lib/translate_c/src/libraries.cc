#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include <ankerl/unordered_dense.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/types.hh>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

namespace {

// The headers ISO C says its library is declared in
constexpr std::array<std::string_view, 29> STANDARD_HEADERS{
    "assert.h",   "complex.h",  "ctype.h",  "errno.h",       "fenv.h",    "float.h",
    "inttypes.h", "iso646.h",   "limits.h", "locale.h",      "math.h",    "setjmp.h",
    "signal.h",   "stdalign.h", "stdarg.h", "stdatomic.h",   "stdbool.h", "stddef.h",
    "stdint.h",   "stdio.h",    "stdlib.h", "stdnoreturn.h", "string.h",  "tgmath.h",
    "threads.h",  "time.h",     "uchar.h",  "wchar.h",       "wctype.h",
};
// The folder a Windows SDK keeps the C library's headers in, and what it names its own with
constexpr std::string_view                UCRT_FOLDER{"ucrt"};
constexpr std::array<std::string_view, 2> UCRT_PREFIXES{"corecrt", "vcruntime"};

[[nodiscard]] auto lowered(std::string text) -> std::string {
    std::ranges::transform(text, text.begin(), [](char c) {
        return static_cast<char>(std::tolower(static_cast<u8>(c)));
    });
    return text;
}

// Whether the system header at `path` is one of the C library's own
[[nodiscard]] auto is_runtime_header(const std::filesystem::path& path) -> bool {
    const auto name{lowered(path.filename().string())};
    if (std::ranges::contains(STANDARD_HEADERS, std::string_view{name})) { return true; }
    if (std::ranges::any_of(UCRT_PREFIXES, [&](auto prefix) { return name.starts_with(prefix); })) {
        return true;
    }
    return std::ranges::any_of(path.parent_path(), [](const std::filesystem::path& part) {
        return lowered(part.string()) == UCRT_FOLDER;
    });
}

// Sorts the files declarations come from into the header's own, the C library's and the rest
class sorter {
  public:
    enum class owner : u8 {
        HEADER,
        RUNTIME,
        OTHER,
    };

  public:
    explicit sorter(const library_options& options)
        : header_{canonical(options.header)}, family_{header_.parent_path()} {
        // The header itself is the file clang was given, which it never counts a system header
        header_is_system_ = std::ranges::any_of(
            options.system_dirs, [&](const auto& dir) { return inside(header_, canonical(dir)); });
    }

    [[nodiscard]] auto of(const origin& from) -> owner {
        if (from.path.empty()) { return owner::OTHER; }
        const auto known{owners_.find(from.path)};
        if (known != owners_.end()) { return known->second; }
        return owners_.emplace(from.path, sorted(from)).first->second;
    }

  private:
    [[nodiscard]] static auto canonical(const std::filesystem::path& path)
        -> std::filesystem::path {
        std::error_code ec;
        const auto      resolved{std::filesystem::weakly_canonical(path, ec)};
        return ec ? path.lexically_normal() : resolved;
    }

    // Whether `path` is in `folder` or below it, which nothing above the folder is
    [[nodiscard]] static auto inside(const std::filesystem::path& path,
                                     const std::filesystem::path& folder) -> bool {
        const auto relative{path.lexically_relative(folder)};
        return !relative.empty() && *relative.begin() != "..";
    }

    [[nodiscard]] auto sorted(const origin& from) const -> owner {
        const auto path{canonical(from.path)};
        const bool system{from.system || (header_is_system_ && path == header_)};
        if (system && is_runtime_header(path)) { return owner::RUNTIME; }
        return inside(path, family_) ? owner::HEADER : owner::OTHER;
    }

  private:
    std::filesystem::path                            header_;
    std::filesystem::path                            family_;
    bool                                             header_is_system_{false};
    ankerl::unordered_dense::map<std::string, owner> owners_;
};

} // namespace

auto assign_libraries(module_t& translated, const library_options& options) -> void {
    if (options.library.empty() && options.runtime.empty()) { return; }
    sorter files{options};
    for (auto& decl : translated.declarations) {
        switch (files.of(decl.from)) {
        case sorter::owner::HEADER:  decl.library = options.library; break;
        case sorter::owner::RUNTIME: decl.library = options.runtime; break;
        case sorter::owner::OTHER:   break;
        }
    }
}

auto c_runtime_library(std::string_view triple) -> std::string_view {
    // ghoti links no C runtime on Windows, where every symbol is imported from a named DLL
    return llvm::Triple{triple}.isOSWindows() ? "ucrtbase" : "";
}

} // namespace ghoti::translate_c
