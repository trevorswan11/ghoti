#include "driver/cmd/repl/shell.hh"

#include <filesystem>
#include <iostream>
#include <string>

#include <fmt/base.h>
#include <fmt/ostream.h>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/string.hh>

#include "compiler/ast/dumper.hh"
#include "compiler/codegen/backend_hooks.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/uir/dumper.hh"
#include "driver/clap/error.hh"

namespace ghoti::cmd {

auto shell::execute() -> stdx::result<void, clap::error> {
    PROFILE_FUNCTION();
    const std::filesystem::path stdin_path = "stdin.gh";
    while (true) {
        fmt::print(">>> ");
        line_.clear();

        if (!std::getline(std::cin, line_)) { break; }
        auto trimmed{stdx::string::trim(line_)};
        if (trimmed == "exit") { break; }
        if (trimmed.empty()) { continue; }

        mod::memory_loader  loader;
        mod::module_manager manager{loader};
        loader.add(stdin_path, std::string{trimmed});

        const auto stdin_mod{manager.try_get_file_module(stdin_path)};
        if (!stdin_mod) {
            return clap::fatal(
                error_stream_, "failed to load input from stdin", clap::error::STDIN_LOAD_FAILED);
        }
        if ((*stdin_mod)->is_errored()) {
            manager.print_all_diagnostics(error_stream_);
            continue;
        }

        // Print debug information from each stage
        ast::dumper dumper{(*stdin_mod)->ast, std::cout};
        dumper.dump();

        sema::context ctx{manager, error_stream_, true, codegen::llvm_backend_hooks()};
        const auto    cfg{sema::cfg_context::from(ctx)};
        const auto    lowered{
            sema::astgen::lower_module(**stdin_mod, {.cfg = cfg, .modules = manager})};
        for (const auto& d : lowered.diagnostics) { fmt::println(error_stream_, "{}", d); }
        fmt::print("{}", sema::uir::dump(lowered.uir));
    }

    return {};
}

} // namespace ghoti::cmd
