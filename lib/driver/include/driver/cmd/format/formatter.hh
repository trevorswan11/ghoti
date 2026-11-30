#pragma once

#include <filesystem>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "compiler/ast/ast.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/format/options.hh"

namespace ghoti::cmd {

namespace format {

// Where the formatted text stops meaning what `original` does: its parse error, or the first line
// of the syntax tree dumps that differs
[[nodiscard]] auto describe_ast_difference(const ast::AST& original, std::string_view formatted)
    -> std::string;

} // namespace format

class formatter final : public command {
  public:
    static constexpr auto KIND{command_kind::FORMAT};

  public:
    explicit formatter(format::options opts,
                       std::ostream&   error_stream = std::cerr,
                       std::ostream&   out_stream   = std::cout)
        : command{error_stream}, out_stream_{out_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

    MAKE_GETTER(opts, const format::options&);

  private:
    [[nodiscard]] auto
    process_target(std::string_view                           source_code,
                   const stdx::option<std::string>&           display_name,
                   stdx::option<const std::filesystem::path&> file_path = stdx::none) -> bool;
    // The failed run's result, reported as a bug when a file would have changed meaning
    [[nodiscard]] auto failed() -> stdx::result<void, clap::error>;

  private:
    std::ostream&   out_stream_;
    format::options opts_;
    // A file the formatter would have changed the meaning of, which is a bug in it
    bool changed_meaning_{false};
};

} // namespace ghoti::cmd
