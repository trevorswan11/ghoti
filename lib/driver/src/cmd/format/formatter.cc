#include "driver/cmd/format/formatter.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdx/assert.hh>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>
#include <stdx/utility.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/dumper.hh"
#include "compiler/ast/formatter.hh"
#include "compiler/syntax/parser.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/format/options.hh"
#include "driver/platform/win32.hh"
#include "ghoti/config.h"
#include "support/diagnostic_renderer.hh"
#include "support/source_file.hh"
#include "support/string_utils.hh"

namespace ghoti::cmd {

namespace format {

auto describe_ast_difference(const ast::AST& original, std::string_view formatted) -> std::string {
    syntax::parser parser{formatted};
    ghoti::arena   arena;
    ast::AST       reparsed;
    const auto     diagnostics{parser.consume(reparsed, arena)};
    if (!diagnostics.empty()) {
        const auto& first{diagnostics[0]};
        const auto  message{first.get_message().value_or(GHOTI_UNKNOWN_ERROR)};
        if (const auto at{first.location()}) {
            const auto shown{at->one_based()};
            return fmt::format(
                "the formatted text doesn't parse at {}:{}: {}", shown.line, shown.column, message);
        }
        return fmt::format("the formatted text doesn't parse: {}", message);
    }

    std::ostringstream before_os, after_os;
    ast::dumper        before{original, before_os}, after{reparsed, after_os};
    before.dump();
    after.dump();

    // Both dumps are walked line by line to the first that differs
    std::istringstream before_in{before_os.str()}, after_in{after_os.str()};
    std::string        before_line, after_line;
    usize              line{0};
    while (true) {
        ++line;
        const bool more_before{static_cast<bool>(std::getline(before_in, before_line))};
        const bool more_after{static_cast<bool>(std::getline(after_in, after_line))};
        if (!more_before) { before_line = "(end)"; }
        if (!more_after) { after_line = "(end)"; }
        if (!more_before && !more_after) {
            return "the syntax trees match, though the formatted text differs";
        }
        if (before_line != after_line) { break; }
    }

    return fmt::format("the syntax trees first differ at line {} of their dumps:\n"
                       "    before: {}\n"
                       "    after:  {}",
                       line,
                       stdx::string::trim(before_line),
                       stdx::string::trim(after_line));
}

} // namespace format

auto formatter::execute() -> stdx::result<void, clap::error> {
#if GHOTI_WINDOWS
    // Text-mode stdout would write CRLF line breaks, unlike `--write`
    win32::set_binary_stdio();
#endif

    if (opts_.reading_stdin) {
        auto source_code{string_utils::read_stream(std::cin)};
        if (std::cin.bad()) {
            return clap::fatal_error(
                error_stream_, "failed to read from stdin", clap::error::STDIN_LOAD_FAILED);
        }

        const auto display_name{
            opts_.stdin_filepath.transform([](const auto& p) { return p.string(); })};
        if (!process_target(source_code, display_name, nullptr)) { return failed(); }
        return {};
    }

    bool success{true};
    for (const auto& path : opts_.input_paths) {
        std::ifstream file{path, std::ios::binary};
        if (!file) {
            clap::warn_error(error_stream_, fmt::format("could not open file '{}'", path.string()));
            success = false;
            continue;
        }

        auto source_code{string_utils::read_stream(file)};
        if (!process_target(source_code, path.string(), &path)) { success = false; }
    }

    if (!success) { return failed(); }
    return {};
}

auto formatter::failed() -> stdx::result<void, clap::error> {
    // A formatter that would change a file's meaning has a bug, which the warnings alone undersell
    if (changed_meaning_) {
        return clap::fatal_error(
            error_stream_,
            fmt::format("the formatter would have changed a file's meaning, which is a bug in the "
                        "formatter. Submit a bug report with the file at {}",
                        GHOTI_ISSUES_URL),
            clap::error::FORMATTING_FAILED);
    }
    return stdx::err{clap::error::FORMATTING_FAILED};
}

auto formatter::process_target(std::string_view                           source_code,
                               const stdx::option<std::string>&           display_name,
                               stdx::option<const std::filesystem::path&> file_path) -> bool {
    syntax::parser parser{source_code};
    ghoti::arena   arena;
    ast::AST       ast;
    const auto     diagnostics{parser.consume(ast, arena)};

    if (!diagnostics.empty()) {
        const source_file    file{source_code};
        const render_options options{
            .color = diagnostics.get_terminal_status().value_or(stdx::is_tty())};
        const render_source source{file_path ? *file_path : std::filesystem::path{"<stdin>"},
                                   display_name.value_or("<stdin>"),
                                   &file};
        for (const auto& diag : diagnostics) {
            render_diagnostic(error_stream_, diag.to_formattable(), source, {}, options) << '\n';
        }
        return false;
    }

    std::ostringstream formatted_os;
    ast::formatter ast_fmt{ast, formatted_os, opts_.max_width, opts_.indent_spaces, source_code};
    ast_fmt.format();
    auto formatted_code{formatted_os.view()};

    // Verify ASTs for each are valid before writing out the result. Unchanged text needs no check
    const bool is_different{source_code != formatted_code};
    if (is_different && !ast::dumper::compare_source_asts(ast, formatted_code)) {
        changed_meaning_ = true;
        const auto target{display_name ? fmt::format("file '{}'", *display_name)
                                       : std::string{"stdin"}};
        if (!opts_.verbose) {
            clap::warn_error(error_stream_,
                             fmt::format("{} was not formatted, since formatting it would change "
                                         "its meaning; rerun with --verbose for details",
                                         target));
            return false;
        }

        clap::warn_error(error_stream_,
                         fmt::format("{} was not formatted, since formatting it would change its "
                                     "meaning: {}",
                                     target,
                                     format::describe_ast_difference(ast, formatted_code)));
        return false;
    }

    if (opts_.check_only) {
        if (is_different) {
            clap::warn_error(error_stream_,
                             display_name ? fmt::format("file '{}' is not formatted", *display_name)
                                          : "stdin is not formatted");
        }
        return !is_different;
    }

    if (opts_.write_in_place) {
        if (is_different && file_path) {
            std::ofstream file{*file_path, std::ios::binary | std::ios::trunc};
            if (!file) {
                clap::warn_error(
                    error_stream_,
                    fmt::format("could not open file '{}' for writing", file_path->string()));
                return false;
            }
            fmt::print(file, "{}", formatted_code);
            if (!file) {
                clap::warn_error(error_stream_,
                                 fmt::format("failed to write to file '{}'", file_path->string()));
                return false;
            }
        }
        return true;
    }

    fmt::print(out_stream_, "{}", formatted_code);
    return true;
}

} // namespace ghoti::cmd
