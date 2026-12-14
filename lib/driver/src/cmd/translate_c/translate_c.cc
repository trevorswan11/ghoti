#include "driver/cmd/translate_c.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/formatter.hh"
#include "compiler/codegen/target.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/syntax/keywords.hh"
#include "compiler/syntax/parser.hh"
#include "driver/clap/error.hh"
#include "ghoti/config.h"
#include "support/diagnostic.hh"
#include "support/diagnostic_renderer.hh"
#include "support/source_file.hh"

#include "translate_c/reader.hh"
#include "translate_c/writer.hh"

namespace ghoti::cmd {

namespace {

// The headers clang's diagnostics point into, each read once
class header_sources {
  public:
    [[nodiscard]] auto find(const std::string& path) -> stdx::option<const source_file&> {
        if (const auto found{files_.find(path)}; found != files_.end()) {
            return found->second ? stdx::option<const source_file&>{*found->second} : stdx::none;
        }

        std::ifstream in{path, std::ios::binary};
        if (!in) {
            files_.emplace(path, stdx::nullable_box<source_file>{});
            return stdx::none;
        }
        std::ostringstream text;
        text << in.rdbuf();
        const auto [slot,
                    _]{files_.emplace(path, stdx::make_nullable_box<source_file>(text.str()))};
        return *slot->second;
    }

  private:
    ankerl::unordered_dense::map<std::string, stdx::nullable_box<source_file>> files_;
};

[[nodiscard]] constexpr auto level_of(translate_c::severity level) noexcept -> diagnostic_level {
    switch (level) {
    case translate_c::severity::ERROR:   return diagnostic_level::ERROR;
    case translate_c::severity::WARNING: return diagnostic_level::WARNING;
    case translate_c::severity::NOTE:    return diagnostic_level::INFO;
    }
    return diagnostic_level::ERROR;
}

// Whether what is written to `stream` is styled: only this process's own stream reaches a terminal
[[nodiscard]] auto colored(const std::ostream& stream) -> bool {
    return (&stream == &std::cerr || &stream == &std::cout) && stdx::is_tty();
}

} // namespace

auto translate_c_cmd::formatted(std::string_view source) -> stdx::option<std::string> {
    syntax::parser parser{source};
    ghoti::arena   arena;
    ast::AST       ast;
    const auto     diagnostics{parser.consume(ast, arena)};
    if (diagnostics.empty()) { return ast::formatter::settled(ast, source); }

    // What was written is the translator's, so a parse error in it is a bug to report
    const source_file    file{source};
    const render_options rendering{.color = colored(error_stream_)};
    const render_source  shown{"<translated>", "<translated>", &file};
    for (const auto& diagnostic : diagnostics) {
        render_diagnostic(error_stream_, diagnostic.to_formattable(), shown, {}, rendering) << '\n';
    }
    return stdx::none;
}

auto translate_c_cmd::execute() -> stdx::result<void, clap::error> {
    if (!std::filesystem::is_regular_file(opts_.header)) {
        return clap::fatal_error(error_stream_,
                                 fmt::format("No such header: '{}'", opts_.header.string()),
                                 clap::error::FILE_NOT_FOUND);
    }
    if (opts_.target && codegen::unsupported_target(*opts_.target)) {
        return clap::fatal_error(error_stream_,
                                 fmt::format("Unknown target '{}'", *opts_.target),
                                 clap::error::INVALID_TARGET);
    }

    const auto reserved{[](std::string_view name) { return syntax::identifier_needs_raw(name); }};
    auto       result{translate_c::read({
        .header               = opts_.header,
        .triple               = opts_.target.value_or(std::string{}),
        .include_dirs         = opts_.include_dirs,
        .system_include_dirs  = opts_.system_include_dirs,
        .defines              = opts_.defines,
        .undefines            = opts_.undefines,
        .forced_includes      = opts_.forced_includes,
        .standard             = opts_.standard,
        .builtin_include_dir  = mod::find_clang_include(),
        .host_system_includes = !opts_.no_system_includes,
        .extra_args           = opts_.clang_args,
        .lowering             = {.is_reserved   = reserved,
                                 .nullability   = !opts_.no_nullability,
                                 .documentation = !opts_.no_doc_comments},
    })};

    header_sources       sources;
    const render_options rendering{.color = colored(error_stream_)};
    for (const auto& diagnostic : result.diagnostics) {
        const auto                located{!diagnostic.path.empty()};
        const diagnostic_snapshot shown{
            .message       = diagnostic.message,
            .span          = located ? stdx::option<source_span>{source_span::point(
                                           {diagnostic.line, diagnostic.column})}
                                     : stdx::none,
            .error_name    = "C_HEADER",
            .level         = level_of(diagnostic.level),
            .primary_label = {},
            .labels        = {},
            .notes         = {},
        };
        const auto text{located ? sources.find(diagnostic.path) : stdx::none};
        const auto source{text ? stdx::option<render_source>{render_source{
                                     diagnostic.path, diagnostic.path, text.get()}}
                               : stdx::none};
        render_diagnostic(error_stream_, shown.to_formattable(), source, {}, rendering) << '\n';
    }

    if (result.failed) {
        // A missing system header is most often a C library this machine has no headers for
        if (result.searched.empty() && !opts_.no_system_includes) {
            clap::warn_error(error_stream_,
                             "No C library headers were found for the target; name their "
                             "directories with '--isystem' or 'C_INCLUDE_PATH'");
        }
        return clap::fatal_error(error_stream_,
                                 fmt::format("'{}' could not be read as C", opts_.header.string()),
                                 clap::error::TRANSLATION_FAILED);
    }

    translate_c::filter(result.translated, opts_.allow, opts_.block);

    // What was left out is listed where the output ends, and is an error when none may be
    const auto left_out{result.translated.skipped.size()};
    if (opts_.strict && left_out != 0) {
        for (const auto& item : result.translated.skipped) {
            clap::warn_error(error_stream_,
                             fmt::format("'{}' is not translated: {}", item.c_name, item.reason));
        }
        return clap::fatal_error(error_stream_,
                                 fmt::format("{} of the header's declarations could not be "
                                             "translated, which '--strict' refuses",
                                             left_out),
                                 clap::error::TRANSLATION_FAILED);
    }
    if (left_out != 0) {
        clap::warn_error(error_stream_,
                         fmt::format("Not translated: {} of what the header declares, each "
                                     "listed with its reason where the output ends",
                                     left_out));
    }
    translate_c::assign_libraries(
        result.translated,
        {.header      = opts_.header,
         .library     = opts_.library,
         .runtime     = opts_.library.empty()
                            ? std::string{}
                            : translate_c::c_runtime_library(result.translated.triple),
         .system_dirs = result.searched});
    const auto source{
        translate_c::write(result.translated,
                           {
                               .banner        = fmt::format("Translated from {} by ghoti {} for {}",
                                                            opts_.header.filename().string(),
                                                            GHOTI_VERSION_STR,
                                                            result.translated.triple),
                               .layout_checks = !opts_.no_layout_checks,
                               .is_reserved   = reserved,
                           })};
    const auto text{formatted(source)};
    if (!text) {
        return clap::fatal_error(error_stream_,
                                 "The translation is not valid ghoti, which is a bug in "
                                 "'translate-c': " GHOTI_ISSUES_URL,
                                 clap::error::TRANSLATION_FAILED);
    }

    if (!opts_.output) {
        out_stream_ << *text;
        return {};
    }
    std::ofstream out{*opts_.output, std::ios::binary};
    if (!out || !(out << *text)) {
        return clap::fatal_error(error_stream_,
                                 fmt::format("Could not write '{}'", opts_.output->string()),
                                 clap::error::IO_ERROR);
    }
    return {};
}

} // namespace ghoti::cmd
