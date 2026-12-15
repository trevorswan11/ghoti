#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/module/c_header_source.hh"
#include "compiler/module/error.hh"
#include "support/string_utils.hh"

namespace ghoti::translate_c { struct read_options; } // namespace ghoti::translate_c

namespace ghoti::cmd {

// How the C headers a build imports are read, as its command line says
struct c_header_options {
    std::vector<std::string> include_dirs{};
    std::vector<std::string> system_include_dirs{};
    std::vector<std::string> defines{};
    std::vector<std::string> undefines{};
    std::string              standard{"gnu17"};
    // Whether the host's own C library and SDK headers are left out of the search
    bool no_system_includes{false};
    // Arguments clang takes as they are when it compiles a C source, after every other
    std::vector<std::string> flags{};

    auto operator==(const c_header_options&) const -> bool = default;
};

// Translates the C headers a build imports, keeping each translation in the project's cache
class c_header_translator final : public mod::c_header_source {
  public:
    // `triple` is the target headers are read for, and `cache_dir` the project's cache folder
    c_header_translator(c_header_options opts, std::string triple, std::filesystem::path cache_dir)
        : opts_{std::move(opts)}, triple_{std::move(triple)}, cache_dir_{std::move(cache_dir)} {}

    [[nodiscard]] auto translated(const std::filesystem::path& header,
                                  const std::filesystem::path& importer_dir,
                                  std::string_view             library)
        -> stdx::result<std::filesystem::path, mod::diagnostic> override;

    // The object the C source `source` compiles to at clang's `-O` `level`, kept in the cache.
    // Bitcode for link-time optimization in its place when `bitcode`
    [[nodiscard]] auto
    compiled(const std::filesystem::path& source, std::string_view level, bool bitcode = false)
        -> stdx::result<std::filesystem::path, mod::diagnostic>;

    // How many headers were read with clang rather than found in the cache
    [[nodiscard]] auto translations() const noexcept -> usize { return translations_.load(); }
    // How many C sources were compiled rather than found in the cache
    [[nodiscard]] auto compilations() const noexcept -> usize { return compilations_.load(); }

  private:
    // How clang reads a file for this build, the file itself left to name
    [[nodiscard]] auto reading() const -> translate_c::read_options;
    // What a cached file made from `file` is named by, before what only its kind adds
    [[nodiscard]] auto key_of(const std::filesystem::path& file) const -> string_utils::digest;

  private:
    c_header_options      opts_;
    std::string           triple_;
    std::filesystem::path cache_dir_;
    // Counted across the threads of an editor's analyses, which share a translator
    std::atomic<usize> translations_{0};
    std::atomic<usize> compilations_{0};
};

} // namespace ghoti::cmd
