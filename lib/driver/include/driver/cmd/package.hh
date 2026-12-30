#pragma once

#include <iostream>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/target.hh"
#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/command.hh"
#include "driver/package/graph.hh"
#include "driver/package/manifest.hh"
#include "target/triple.hh"

namespace ghoti::cmd {

namespace packages {

// What is done with the package's artifacts
enum class action : u8 {
    BUILD,
    RUN,
    TEST,
};

// What `ghoti add` adds to the package the working folder is in
struct add_options {
    // The folder of the package to depend on
    std::string path{};
    // The name it is imported by, that package's own name when empty
    std::string name{};
    // The folder the package is looked for from, the working folder when empty
    std::string from{};
};

// What `ghoti new` writes
struct new_options {
    // The package's name, and the folder it is made in unless `folder` names another
    std::string name{};
    std::string folder{};
    // Whether the package starts as a library rather than a program
    bool library{false};
};

struct options {
    action what{action::BUILD};
    // The artifact to build, run or test, every one that applies when empty
    std::string artifact{};
    std::string profile{"debug"};
    // Where built artifacts are written, `ghoti-out/<profile>` in the package when none is given
    std::string out_dir{};
    // The folder the package is looked for from, the working folder when empty
    std::string from{};
    // What every artifact's build shares: the target, the CPU, warnings and the cache folder
    build::raw_options shared{};
    // Arguments handed to the program `run` starts or the tests `test` runs
    std::vector<std::string> program_args{};
    // The forms of their code `build` writes beside every artifact, past what each asks for
    std::vector<package::emit_kind> emit{};
};

} // namespace packages

// Builds, runs or tests the artifacts of the package the working folder is in
class package_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::PACKAGE};

  public:
    explicit package_cmd(packages::options opts, std::ostream& error_stream = std::cerr)
        : command{error_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

    MAKE_GETTER(opts, const packages::options&);

  private:
    // The artifacts `opts_.what` is done with for `target`, in the manifest's order
    [[nodiscard]] auto chosen(const package::node& built, const target::target_facts& target) const
        -> stdx::result<std::vector<package::artifact>, clap::error>;
    // Says that `manifest` has no artifact of the name asked for
    [[nodiscard]] auto no_artifact(const package::manifest& manifest) const
        -> stdx::err<clap::error>;
    // The command line flags a build of `artifact` under `profile` would be given by hand
    [[nodiscard]] auto flags_for(const package::graph&    packages,
                                 const package::artifact& artifact,
                                 const package::profile&  profile) const -> build::raw_options;

  private:
    packages::options opts_;
};

// Adds a dependency to the package's manifest, leaving the rest of the file as it was written
class add_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::ADD};

  public:
    explicit add_cmd(packages::add_options opts, std::ostream& error_stream = std::cerr)
        : command{error_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

  private:
    packages::add_options opts_;
};

// Writes a new package: a manifest, a first source file and what git should leave out
class new_cmd final : public command {
  public:
    static constexpr auto KIND{command_kind::NEW};

  public:
    explicit new_cmd(packages::new_options opts, std::ostream& error_stream = std::cerr)
        : command{error_stream}, opts_{std::move(opts)} {}

    [[nodiscard]] auto execute() -> stdx::result<void, clap::error> override;
    [[nodiscard]] auto get_kind() const noexcept -> command_kind override { return KIND; }

  private:
    packages::new_options opts_;
};

} // namespace ghoti::cmd
