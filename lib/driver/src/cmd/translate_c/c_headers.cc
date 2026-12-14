#include "driver/cmd/c_headers.hh"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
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
    if (errors != 0 && result.searched.empty()) {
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

auto c_header_translator::translated(const std::filesystem::path& header,
                                     const std::filesystem::path& importer_dir,
                                     std::string_view             library)
    -> stdx::result<std::filesystem::path, mod::diagnostic> {
    PROFILE_FUNCTION();
    translate_c::read_options reading{
        .header               = {},
        .triple               = triple_,
        .include_dirs         = opts_.include_dirs,
        .system_include_dirs  = opts_.system_include_dirs,
        .defines              = opts_.defines,
        .undefines            = opts_.undefines,
        .forced_includes      = {},
        .standard             = opts_.standard,
        .builtin_include_dir  = mod::find_lib_path("libc/include"),
        .host_system_includes = !opts_.no_system_includes,
        .extra_args           = {},
        .lowering = {.is_reserved =
                         [](std::string_view name) { return syntax::identifier_needs_raw(name); },
                     .nullability   = true,
                     .documentation = true},
    };
    const auto found{translate_c::find_header(header, importer_dir, reading)};
    if (!found) {
        return mod::make_mod_err(
            fmt::format("No C header '{}' beside the importing file or in the include search",
                        header.generic_string()),
            mod::error::C_HEADER_NOT_FOUND);
    }
    reading.header = *found;

    // One file per header, way of reading it and compiler, so the same import is the same module
    string_utils::digest key;
    key.add(found->generic_string()).add(triple_).add(opts_.standard);
    key.add(opts_.no_system_includes ? "1" : "0");
    for (const auto* list :
         {&opts_.include_dirs, &opts_.system_include_dirs, &opts_.defines, &opts_.undefines}) {
        key.add(fmt::format("{}", list->size()));
        for (const auto& item : *list) { key.add(item); }
    }
    key.add(file_cache::stamp_line(self_exe_path())).add(library);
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
            .banner  = fmt::format("Translated from {} by ghoti {} for {}, and again "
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
