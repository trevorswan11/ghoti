#include "helpers/analysis.hh"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/utility.hh>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/backend_hooks.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/dumper.hh"
#include "compiler/module/file_loader.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/sema.hh"
#include "compiler/target/triple.hh"
#include "support/tempfile.hh"
#include "support/test.hh"

namespace ghoti::tests::helpers {

namespace {

auto configure(sema::context& ctx, const analysis_settings& settings) -> void {
    ctx.testing     = settings.testing;
    ctx.build_mode  = settings.build_mode;
    ctx.entry_point = settings.entry && !settings.testing;
    DISCARD(ctx.warnings.set("deprecated", settings.deprecated_policy));
    DISCARD(ctx.warnings.set("unused", settings.unused_policy));
    DISCARD(ctx.warnings.set("unused-mut", settings.unused_mut_policy));
    ctx.eval_step_limit = settings.eval_step_limit;
    ctx.comptime_seed   = settings.comptime_seed;
    ctx.target_opts     = settings.target_opts;
    ctx.runtime_safety  = settings.runtime_safety;
}

[[nodiscard]] auto make_manager(mod::source_loader& loader, library_list libraries)
    -> stdx::box<mod::module_manager> {
    auto modules{stdx::make_box<mod::module_manager>(loader)};
    for (const auto& [name, path] : libraries) { DISCARD(modules->add_library_module(name, path)); }
    return modules;
}

[[nodiscard]] auto cfg_of(const sema::context&     ctx,
                          const analysis_settings& settings,
                          mod::module_manager&     modules) -> sema::cfg_context {
    return {.target_opts    = ctx.target_opts,
            .facts          = target::target_facts::resolve(settings.target_opts.triple_str),
            .build_mode     = ctx.build_mode,
            .runtime_safety = ctx.runtime_safety,
            .testing        = settings.testing,
            .modules        = modules,
            .backend        = &codegen::llvm_backend_hooks()};
}

} // namespace

auto analyze_source(std::string_view source, const analysis_settings& settings)
    -> stdx::box<analyzed_program> {
    constexpr std::string_view ROOT{"test.gh"};
    auto                       loader{stdx::make_box<mod::memory_loader>()};
    loader->add(ROOT, std::string{source});
    auto run{analyze_files(*loader, ROOT, settings)};
    run->loader = std::move(loader);
    return run;
}

auto analyze_files(mod::source_loader&          loader,
                   const std::filesystem::path& root_path,
                   const analysis_settings&     settings,
                   library_list                 libraries) -> stdx::box<analyzed_program> {
    auto run{stdx::make_box<analyzed_program>()};
    run->modules = make_manager(loader, libraries);
    run->ctx     = stdx::make_box<sema::context>(
        *run->modules, std::cerr, false, codegen::llvm_backend_hooks());
    run->backend = stdx::make_box<codegen::backend>(*run->ctx);
    const auto root{run->modules->try_get_file_module(root_path)};
    REQUIRE(root);
    REQUIRE_FALSE((*root)->is_errored());
    configure(*run->ctx, settings);
    auto&      ctx{*run->ctx};
    const auto cfg{cfg_of(ctx, settings, *run->modules)};
    run->lowered = sema::astgen::lower_reachable(**root, {.cfg = cfg, .modules = *run->modules});
    if (settings.entry) {
        REQUIRE(sema::astgen::lower_start({.cfg = cfg, .modules = *run->modules}, run->lowered));
    }
    for (const auto& item : run->lowered) { REQUIRE(item.result.diagnostics.empty()); }
    sema::analyze_options opts{.check_all = settings.check_all,
                               .index     = settings.index,
                               .test_all  = settings.test_all,
                               .cancel    = settings.cancel};
    for (const auto& path : settings.checked_before) {
        const auto checked{run->modules->find_file_module(path)};
        REQUIRE(checked);
        opts.checked_before.insert(checked.raw());
    }
    run->out.emplace(sema::analyze(ctx, {.root = root->get(), .modules = run->lowered}, opts));
    if (settings.index) {
        for (auto& item : run->lowered) { sema::astgen::index_names(item); }
    }
    return run;
}

auto check_program(mod::source_loader&          loader,
                   const std::filesystem::path& root,
                   const analysis_settings&     settings,
                   library_list                 libraries) -> build_check {
    const auto  run{analyze_files(loader, root, settings, libraries)};
    const auto& out{*run->out};
    if (!out.succeeded()) { return {.detail = fmt::format("{}", out.diagnostics)}; }
    return {.built = true};
}

auto check_source(std::string_view source, const analysis_settings& settings) -> build_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{source});
    return check_program(loader, "main.gh", settings);
}

auto diagnostics_of(mod::source_loader&          loader,
                    const std::filesystem::path& root_path,
                    const analysis_settings&     settings,
                    library_list                 libraries) -> program_diagnostics {
    auto modules{make_manager(loader, libraries)};
    auto out{diagnostics_of(*modules, root_path, settings)};
    out.modules.emplace(std::move(modules));
    return out;
}

auto diagnostics_of(mod::module_manager&         modules,
                    const std::filesystem::path& root_path,
                    const analysis_settings&     settings) -> program_diagnostics {
    const auto root{modules.try_get_file_module(root_path)};
    REQUIRE(root);
    REQUIRE_FALSE((*root)->is_errored());

    sema::context ctx{modules, std::cerr, false, codegen::llvm_backend_hooks()};
    configure(ctx, settings);
    const auto cfg{cfg_of(ctx, settings, modules)};

    // AstGen's errors stop the build before Sema, as they do in the driver
    program_diagnostics out;
    auto lowered{sema::astgen::lower_reachable(**root, {.cfg = cfg, .modules = modules})};
    for (auto& item : lowered) {
        for (auto& d : item.result.diagnostics) { out.errors.emplace_back(std::move(d)); }
    }
    if (!out.errors.empty()) { return out; }

    auto analyzed{sema::analyze(
        ctx, {.root = root->get(), .modules = lowered}, {.check_all = settings.check_all})};
    out.errors   = std::move(analyzed.diagnostics);
    out.warnings = std::move(analyzed.warnings);
    return out;
}

auto analyzed_gir(std::string_view source) -> std::string {
    const auto  run{analyze_source(source)};
    const auto& out{*run->out};
    if (!out.succeeded()) { FAIL("Sema reported:\n" << fmt::format("{}", out.diagnostics)); }
    std::ostringstream text;
    gir::dumper        dumper{text};
    dumper.set_show_flags(true);
    dumper.dump(*out.gir);
    return text.str();
}

namespace {

// The errors of a program whose root is `source`, built with std available
[[nodiscard]] auto errors_with_std(std::string_view source) -> sema::diagnostics {
    tempfile root{"with_std.gh"};
    {
        std::ofstream out{root.path};
        out << source;
    }
    mod::file_loader                                    loader;
    const std::pair<std::string, std::filesystem::path> std_lib{"std", UNWRAP(mod::find_stdlib())};
    return helpers::diagnostics_of(loader, root.path, {}, {&std_lib, 1}).errors;
}

} // namespace

auto messages_with_std(std::string_view source) -> std::vector<std::string> {
    std::vector<std::string> messages;
    for (const auto& d : errors_with_std(source)) {
        if (const auto message{d.get_message()}) { messages.emplace_back(*message); }
    }
    return messages;
}

auto codes_with_std(std::string_view source) -> std::vector<sema::error> {
    std::vector<sema::error> codes;
    for (const auto& d : errors_with_std(source)) { codes.emplace_back(d.get_error()); }
    return codes;
}

} // namespace ghoti::tests::helpers
