#pragma once

#include <iostream>
#include <ostream>
#include <string>
#include <utility>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"

namespace ghoti::cmd {

namespace info {

struct targets_options {
    // The triple `--cpus` and `--features` describe, the host's when none is given
    stdx::option<std::string> target{};
    bool                      cpus{false};
    bool                      features{false};
    // One JSON object on a line, for a program to read
    bool json{false};
};

} // namespace info

// Prints what `--target`, `--cpu` and `--features` accept in this build of the compiler
class targets_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::TARGETS};

  public:
    explicit targets_cmd(info::targets_options opts,
                         std::ostream&         error_stream = std::cerr,
                         std::ostream&         out_stream   = std::cout)
        : command{error_stream}, out_stream_{out_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

    MAKE_GETTER(opts, const info::targets_options&);

  private:
    std::ostream&         out_stream_;
    info::targets_options opts_;
};

} // namespace ghoti::cmd
