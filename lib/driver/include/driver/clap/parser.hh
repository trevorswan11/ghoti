#pragma once

#include <iostream>
#include <ostream>
#include <string>
#include <vector>

#include <CLI/App.hpp>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "driver/clap/error.hh"
#include "driver/cmd/build/options.hh"
#include "driver/cmd/command.hh"
#include "driver/cmd/format/options.hh"
#include "driver/cmd/lsp/workspace_scan.hh"
#include "driver/cmd/package.hh"
#include "driver/cmd/translate_c.hh"
#include "driver/platform/win32.hh"

namespace ghoti::clap {

class parser {
  public:
    parser(i32           argc,
           char**        argv,
           std::ostream& error_stream = std::cerr,
           bool          ensure_utf8  = true) noexcept;

    auto parse() -> stdx::result<stdx::box<cmd::command>, error>;

  private:
    [[nodiscard]] auto setup_repl_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_lsp_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_build_obj_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_build_exe_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_build_lib_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_test_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_run_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_fmt_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_analyze_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_targets_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_env_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_translate_c_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_build_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_new_subcmd() -> gsl::not_null<CLI::App*>;
    [[nodiscard]] auto setup_add_subcmd() -> gsl::not_null<CLI::App*>;

  private:
    i32           argc_;
    char**        argv_;
    std::ostream& error_stream_;

    CLI::App                 app_;
    cmd::build::raw_options  build_obj_opts_;
    cmd::build::raw_options  build_exe_opts_;
    cmd::build::raw_options  build_lib_opts_;
    cmd::build::raw_options  test_opts_;
    cmd::build::raw_options  run_opts_;
    cmd::build::raw_options  analyze_opts_;
    bool                     analyze_as_test_{false};
    cmd::format::raw_options fmt_opts_;
    std::string              targets_target_;
    bool                     targets_cpus_{false};
    bool                     targets_features_{false};
    bool                     targets_json_{false};
    bool                     env_json_{false};
    std::vector<std::string> env_names_;
    cmd::translate::options  translate_c_opts_;
    std::string              translate_c_target_;
    std::string              translate_c_output_;
    // `ghoti build`, and `run` and `test` when they are given no file
    cmd::packages::options     package_opts_;
    cmd::packages::new_options new_opts_;
    cmd::packages::add_options add_opts_;
    std::string                run_bin_;
    bool                       run_no_default_features_{false};
    bool                       test_no_default_features_{false};
    std::string                run_profile_{"debug"};
    std::string                test_profile_{"debug"};
    i32                        lsp_debounce_ms_{150};
    std::vector<std::string>   lsp_workspace_excludes_{lsp::DEFAULT_WORKSPACE_EXCLUDES};
    i32 lsp_workspace_file_cap_{static_cast<i32>(lsp::DEFAULT_WORKSPACE_FILE_CAP)};
    // The analysis flags `ghoti lsp` takes as defaults under the editor's settings
    cmd::build::raw_options lsp_analysis_opts_;
    std::string             lsp_log_file_;
    bool                    lsp_supervised_{false};

#if GHOTI_WINDOWS
    win32::rich_console console_;
#endif
};

} // namespace ghoti::clap
