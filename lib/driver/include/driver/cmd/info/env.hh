#pragma once

#include <iostream>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <stdx/result.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/command.hh"

namespace ghoti::cmd {

namespace info {

struct env_entry {
    std::string name;
    std::string value;
};

// What the compiler knows about itself and where it finds its libraries, in print order
[[nodiscard]] auto env_entries() -> std::vector<env_entry>;

} // namespace info

// Prints the compiler's configuration as `name=value` lines, or only the values of `names`, or
// either as a JSON object
class env_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::ENV};

  public:
    explicit env_cmd(std::vector<std::string> names,
                     std::ostream&            error_stream = std::cerr,
                     std::ostream&            out_stream   = std::cout,
                     bool                     json         = false)
        : command{error_stream}, out_stream_{out_stream}, names_{std::move(names)}, json_{json} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

    MAKE_GETTER(names, const std::vector<std::string>&);
    MAKE_GETTER(json, bool);

  private:
    std::ostream&            out_stream_;
    std::vector<std::string> names_;
    // One JSON object of name to value, in place of lines
    bool json_;
};

} // namespace ghoti::cmd
