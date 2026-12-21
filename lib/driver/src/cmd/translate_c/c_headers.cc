#include "driver/cmd/c_headers.hh"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/formatter.hh"
#include "compiler/module/error.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/parser.hh"
#include "ghoti/config.h"
#include "support/file_cache.hh"
#include "support/string_utils.hh"
#include "support/subprocess.hh"
#include "translate_c/model.hh"
#include "translate_c/reader.hh"
#include "translate_c/writer.hh"

namespace ghoti::cmd {

namespace {

// How many of clang's errors an import's own error quotes
constexpr usize QUOTED_ERRORS{3};
// Translations nothing has imported for this long are deleted when a new one is stored
constexpr std::chrono::hours UNUSED_TRANSLATION_AGE{24 * 30};

// What clang said went wrong, the first few errors each on a line of its own
[[nodiscard]] auto failure_message(const std::filesystem::path&    header,
                                   const translate_c::read_result& result) -> std::string {
    auto  message{fmt::format("'{}' could not be read as C", header.filename().string())};
    usize errors{0};
    for (const auto& said : result.diagnostics) {
        if (said.level != translate_c::severity::ERROR) { continue; }
        if (++errors > QUOTED_ERRORS) { continue; }
        if (said.path.empty()) {
            message += fmt::format("\n{}", said.message);
        } else {
            message += fmt::format("\n{}:{}:{}: {}",
                                   std::filesystem::path{said.path}.filename().string(),
                                   said.line + 1,
                                   said.column + 1,
                                   said.message);
        }
    }
    if (errors > QUOTED_ERRORS) {
        message += fmt::format("\nand {} more; 'ghoti translate-c' reports each in full",
                               errors - QUOTED_ERRORS);
    }
    // Only a header that wasn't found is helped by being told where headers are looked for
    const bool missing{std::ranges::any_of(result.diagnostics, [](const auto& said) {
        return said.level == translate_c::severity::ERROR &&
               said.message.contains("file not found");
    })};
    if (missing && result.searched.empty()) {
        message += "\nNo C library headers were found for the target; name their directories "
                   "with '--isystem' or 'C_INCLUDE_PATH'";
    }
    return message;
}

// The translation laid out as `ghoti fmt` would, none when it isn't valid ghoti
[[nodiscard]] auto formatted(std::string_view source) -> stdx::option<std::string> {
    syntax::parser parser{source};
    ghoti::arena   arena;
    ast::AST       ast;
    if (!parser.consume(ast, arena).empty()) { return stdx::none; }
    return ast::formatter::settled(ast, source);
}

} // namespace

auto c_header_translator::reading() const -> translate_c::read_options {
    return {
        .header               = {},
        .triple               = triple_,
        .include_dirs         = opts_.include_dirs,
        .system_include_dirs  = opts_.system_include_dirs,
        .defines              = opts_.defines,
        .undefines            = opts_.undefines,
        .forced_includes      = {},
        .standard             = opts_.standard,
        .builtin_include_dir  = mod::find_clang_include(),
        .host_system_includes = !opts_.no_system_includes,
        .extra_args           = {},
        .lowering = {.is_reserved =
                         [](std::string_view name) { return syntax::identifier_needs_raw(name); },
                     .nullability   = true,
                     .documentation = true},
    };
}

auto c_header_translator::key_of(const std::filesystem::path& file) const -> string_utils::digest {
    string_utils::digest key;
    key.add(file.generic_string()).add(triple_).add(opts_.standard);
    key.add(opts_.no_system_includes ? "1" : "0");
    for (const auto* list :
         {&opts_.include_dirs, &opts_.system_include_dirs, &opts_.defines, &opts_.undefines}) {
        key.add(fmt::format("{}", list->size()));
        for (const auto& item : *list) { key.add(item); }
    }
    key.add(file_cache::stamp_line(self_exe_path()));
    return key;
}

auto c_header_translator::compiled(const std::filesystem::path&        source,
                                   const translate_c::compile_options& how)
    -> stdx::result<std::filesystem::path, mod::diagnostic> {
    PROFILE_FUNCTION();
    std::error_code ec;
    const auto      found{std::filesystem::absolute(source, ec).lexically_normal()};
    if (!std::filesystem::is_regular_file(found, ec)) {
        return mod::make_mod_err(fmt::format("No C source '{}'", source.generic_string()),
                                 mod::error::C_HEADER_NOT_FOUND);
    }
    auto options{reading()};
    options.header     = found;
    options.extra_args = opts_.flags;

    // One object per source, way of compiling it and compiler
    auto key{key_of(found)};
    key.add(how.level);
    key.add(how.bitcode ? "bitcode" : "object");
    key.add(how.debug_info ? "debug" : "bare");
    for (const auto& flag : opts_.flags) { key.add(flag); }
    const auto cached{
        cache_dir_ / "c" /
        fmt::format("{}-{:016x}.{}", found.stem().string(), key.value(), how.bitcode ? "bc" : "o")};
    const auto reuse{[&] {
        if (!file_cache::is_current(cached)) { return false; }
        file_cache::mark_used(cached);
        return true;
    }};
    if (reuse()) { return cached; }
    if (!file_cache::prepare_local_dir(cache_dir_)) {
        return mod::make_mod_err(fmt::format("The cache folder '{}' can't be written, which the "
                                             "object of a C source is kept in",
                                             cache_dir_.generic_string()),
                                 mod::error::C_HEADER_UNREADABLE);
    }
    const file_cache::build_lock compiling{cached};
    if (reuse()) { return cached; }

    ++compilations_;
    std::filesystem::create_directories(cached.parent_path(), ec);
    auto built{cached};
    built += ".tmp";
    const auto result{translate_c::compile(options, built, how)};
    if (result.failed) {
        std::filesystem::remove(built, ec);
        return mod::make_mod_err(failure_message(found, result), mod::error::C_HEADER_UNREADABLE);
    }

    std::vector<std::filesystem::path> sources;
    for (const auto& file : result.included) {
        sources.emplace_back(std::filesystem::absolute(file, ec).lexically_normal());
    }
    if (!std::ranges::contains(sources, found)) { sources.emplace_back(found); }
    const bool stored{file_cache::store(built, cached, sources)};
    std::filesystem::remove(built, ec);
    if (!stored) {
        return mod::make_mod_err(fmt::format("The object of '{}' could not be written to '{}'",
                                             found.filename().string(),
                                             cached.generic_string()),
                                 mod::error::C_HEADER_UNREADABLE);
    }
    file_cache::prune_unused(cached.parent_path(), UNUSED_TRANSLATION_AGE);
    return cached;
}

auto c_header_translator::translated(const std::filesystem::path& header,
                                     const std::filesystem::path& importer_dir,
                                     std::string_view             library)
    -> stdx::result<std::filesystem::path, mod::diagnostic> {
    PROFILE_FUNCTION();
    auto       reading{this->reading()};
    const auto found{translate_c::find_header(header, importer_dir, reading)};
    if (!found) {
        return mod::make_mod_err(
            fmt::format("No C header '{}' beside the importing file or in the include search",
                        header.generic_string()),
            mod::error::C_HEADER_NOT_FOUND);
    }
    reading.header = *found;

    // One file per header, way of reading it and compiler, so the same import is the same module
    auto key{key_of(*found)};
    key.add(library);
    const auto cached{cache_dir_ / "c" /
                      fmt::format("{}-{:016x}.gh", found->stem().string(), key.value())};

    const auto reuse{[&] {
        if (!file_cache::is_current(cached)) { return false; }
        file_cache::mark_used(cached);
        return true;
    }};
    if (reuse()) { return cached; }
    if (!file_cache::prepare_local_dir(cache_dir_)) {
        return mod::make_mod_err(fmt::format("The cache folder '{}' can't be written, which the "
                                             "translation of a C header is kept in",
                                             cache_dir_.generic_string()),
                                 mod::error::C_HEADER_UNREADABLE);
    }
    // Another process may be translating the same header, which is then there to reuse
    const file_cache::build_lock translating{cached};
    if (reuse()) { return cached; }

    ++translations_;
    auto result{translate_c::read(reading)};
    if (result.failed) {
        return mod::make_mod_err(failure_message(*found, result), mod::error::C_HEADER_UNREADABLE);
    }
    translate_c::assign_libraries(
        result.translated,
        {.header      = *found,
         .library     = std::string{library},
         .runtime     = translate_c::c_runtime_library(result.translated.triple),
         .system_dirs = result.searched});
    const auto source{translate_c::write(
        result.translated,
        {
            .banner = fmt::format("Translated from {} by ghoti {} for {}, and again "
                                  "whenever the header changes",
                                  found->filename().string(),
                                  GHOTI_VERSION_STR,
                                  result.translated.triple),
            // The header was read for this very build, so there is no other layout to check
            .layout_checks = false,
            .is_reserved   = reading.lowering.is_reserved,
        })};
    const auto text{formatted(source)};
    if (!text) {
        return mod::make_mod_err(
            fmt::format("The translation of '{}' is not valid ghoti, which is a bug in the "
                        "translator: " GHOTI_ISSUES_URL,
                        found->filename().string()),
            mod::error::C_HEADER_UNREADABLE);
    }

    std::vector<std::filesystem::path> sources;
    for (const auto& file : result.included) {
        std::error_code ec;
        sources.emplace_back(std::filesystem::absolute(file, ec).lexically_normal());
    }
    if (!std::ranges::contains(sources, *found)) { sources.emplace_back(*found); }
    if (!file_cache::store_text(*text, cached, sources)) {
        return mod::make_mod_err(fmt::format("The translation of '{}' could not be written to '{}'",
                                             found->filename().string(),
                                             cached.generic_string()),
                                 mod::error::C_HEADER_UNREADABLE);
    }
    file_cache::prune_unused(cached.parent_path(), UNUSED_TRANSLATION_AGE);
    return cached;
}

} // namespace ghoti::cmd
