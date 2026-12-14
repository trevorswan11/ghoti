#pragma once

#include <filesystem>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"

namespace ghoti::cmd {

namespace translate {

struct options {
    std::filesystem::path header{};
    // Where the ghoti source is written, standard output when none is given
    stdx::option<std::filesystem::path> output{};
    // The triple the header is read for, the host's when none is given
    stdx::option<std::string> target{};
    std::vector<std::string>  include_dirs{};
    std::vector<std::string>  system_include_dirs{};
    std::vector<std::string>  defines{};
    std::vector<std::string>  undefines{};
    std::vector<std::string>  forced_includes{};
    std::string               standard{"gnu17"};
    // Whether the host's own C library and SDK headers are left out of the search
    bool no_system_includes{false};
    // Name patterns of the declarations to keep, all when empty, and of the ones to leave out
    std::vector<std::string> allow{};
    std::vector<std::string> block{};
    // The library every `extern` declaration is linked from
    std::string library{};
    // Whether `_Nonnull` pointers stay pointers, where they are references otherwise
    bool no_nullability{false};
    // Whether C's comments and the layout assertions are left out of what is written
    bool no_doc_comments{false};
    bool no_layout_checks{false};
    // Whether anything the header declares that isn't translated is an error
    bool strict{false};
    // Arguments after `--`, handed to clang as they are
    std::vector<std::string> clang_args{};
};

} // namespace translate

// Reads a C header and writes the ghoti declarations for what it declares
class translate_c_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::TRANSLATE_C};

  public:
    explicit translate_c_cmd(translate::options opts,
                             std::ostream&      error_stream = std::cerr,
                             std::ostream&      out_stream   = std::cout)
        : command{error_stream}, out_stream_{out_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

    MAKE_GETTER(opts, const translate::options&);

  private:
    // The formatted ghoti source for what was read, none when it doesn't parse as ghoti
    [[nodiscard]] auto formatted(std::string_view source) -> stdx::option<std::string>;

  private:
    std::ostream&      out_stream_;
    translate::options opts_;
};

} // namespace ghoti::cmd
