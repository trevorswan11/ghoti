#include "helpers/uir_sema.hh"

#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <stdx/memory.hh>
#include <stdx/utility.hh>

#include "compiler/codegen/target.hh"
#include "compiler/gir/dumper.hh"
#include "compiler/gir/module.hh"
#include "compiler/module/memory_loader.hh"
#include "compiler/module/module.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/sema/analyzer.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/error.hh"
#include "compiler/uir/astgen.hh"
#include "compiler/uir/sema/sema.hh"
#include "compiler/uir/uir.hh"

namespace ghoti::tests::helpers {

namespace {

auto configure(sema::analyzer& analyzer, const pipeline_settings& settings) -> void {
    analyzer.set_testing(settings.testing);
    analyzer.set_optimize_mode(settings.build_mode);
    analyzer.set_entry_point(settings.entry && !settings.testing);
    analyzer.set_deprecation_policy(settings.deprecated_policy);
    auto& ctx{analyzer.get_ctx()};
    ctx.target_opts    = settings.target_opts;
    ctx.runtime_safety = settings.runtime_safety;
}

[[nodiscard]] auto make_manager(mod::source_loader& loader, library_list libraries)
    -> stdx::box<mod::module_manager> {
    auto modules{stdx::make_box<mod::module_manager>(loader)};
    for (const auto& [name, path] : libraries) { DISCARD(modules->add_library_module(name, path)); }
    return modules;
}

[[nodiscard]] auto cfg_of(const sema::context&     ctx,
                          const pipeline_settings& settings,
                          mod::module_manager&     modules) -> sema::cfg_context {
    return {.target_opts    = ctx.target_opts,
            .facts          = codegen::target_facts::resolve(settings.target_opts.triple_str),
            .build_mode     = ctx.build_mode,
            .runtime_safety = ctx.runtime_safety,
            .testing        = settings.testing,
            .modules        = modules};
}

} // namespace

auto run_uir_sema(std::string_view source, const pipeline_settings& settings)
    -> stdx::box<uir_sema_run> {
    constexpr std::string_view ROOT{"test.gh"};
    auto                       loader{stdx::make_box<mod::memory_loader>()};
    loader->add(ROOT, std::string{source});
    auto run{run_uir_sema_files(*loader, ROOT, settings)};
    run->loader = std::move(loader);
    return run;
}

auto run_uir_sema_files(mod::source_loader&          loader,
                        const std::filesystem::path& root_path,
                        const pipeline_settings&     settings,
                        library_list                 libraries) -> stdx::box<uir_sema_run> {
    auto run{stdx::make_box<uir_sema_run>()};
    run->modules  = make_manager(loader, libraries);
    run->analyzer = stdx::make_box<sema::analyzer>(*run->modules, std::cerr, false);
    const auto root{run->modules->try_get_file_module(root_path)};
    REQUIRE(root);
    REQUIRE_FALSE((*root)->is_errored());
    configure(*run->analyzer, settings);
    auto&      ctx{run->analyzer->get_ctx()};
    const auto cfg{cfg_of(ctx, settings, *run->modules)};
    run->lowered = uir::lower_reachable(**root, {.cfg = cfg, .modules = *run->modules});
    if (settings.entry) {
        REQUIRE(uir::lower_start({.cfg = cfg, .modules = *run->modules}, run->lowered));
    }
    for (const auto& item : run->lowered) { REQUIRE(item.result.diagnostics.empty()); }
    run->out.emplace(
        uir::sema::analyze(ctx,
                           {.root = root->get(), .modules = run->lowered},
                           {.check_all = settings.check_all, .index = settings.index}));
    if (settings.index) {
        for (auto& item : run->lowered) { uir::index_names(item); }
    }
    return run;
}

auto check_program(mod::source_loader&          loader,
                   const std::filesystem::path& root,
                   const pipeline_settings&     settings,
                   library_list                 libraries) -> uir_check {
    const auto  run{run_uir_sema_files(loader, root, settings, libraries)};
    const auto& out{*run->out};
    if (out.stopped_at) { return {.detail = fmt::format("stopped at {}", out.stopped_at->what)}; }
    if (!out.succeeded()) { return {.detail = fmt::format("{}", out.diagnostics)}; }
    return {.built = true};
}

auto check_source(std::string_view source, const pipeline_settings& settings) -> uir_check {
    mod::memory_loader loader;
    loader.add("main.gh", std::string{source});
    return check_program(loader, "main.gh", settings);
}

auto uir_diagnostics(mod::source_loader&          loader,
                     const std::filesystem::path& root_path,
                     const pipeline_settings&     settings,
                     library_list                 libraries) -> program_diagnostics {
    auto modules{make_manager(loader, libraries)};
    auto out{uir_diagnostics(*modules, root_path, settings)};
    out.modules.emplace(std::move(modules));
    return out;
}

auto uir_diagnostics(mod::module_manager&         modules,
                     const std::filesystem::path& root_path,
                     const pipeline_settings&     settings) -> program_diagnostics {
    const auto root{modules.try_get_file_module(root_path)};
    REQUIRE(root);
    REQUIRE_FALSE((*root)->is_errored());

    sema::analyzer analyzer{modules, std::cerr, false};
    configure(analyzer, settings);
    auto&      ctx{analyzer.get_ctx()};
    const auto cfg{cfg_of(ctx, settings, modules)};

    // AstGen's errors stop the build before Sema, as they do in the driver
    program_diagnostics out;
    auto                lowered{uir::lower_reachable(**root, {.cfg = cfg, .modules = modules})};
    for (auto& item : lowered) {
        for (auto& d : item.result.diagnostics) { out.errors.emplace_back(std::move(d)); }
    }
    if (!out.errors.empty()) { return out; }

    auto analyzed{uir::sema::analyze(
        ctx, {.root = root->get(), .modules = lowered}, {.check_all = settings.check_all})};
    if (analyzed.stopped_at) { FAIL("UIR Sema stopped at " << analyzed.stopped_at->what); }
    out.errors   = std::move(analyzed.diagnostics);
    out.warnings = std::move(analyzed.warnings);
    return out;
}

auto uir_gir(std::string_view source) -> std::string {
    const auto  run{run_uir_sema(source)};
    const auto& out{*run->out};
    if (out.stopped_at) { FAIL("UIR Sema stopped at " << out.stopped_at->what); }
    if (!out.succeeded()) { FAIL("UIR Sema reported:\n" << fmt::format("{}", out.diagnostics)); }
    std::ostringstream text;
    gir::dumper        dumper{text};
    dumper.set_show_flags(true);
    dumper.dump(*out.gir);
    return text.str();
}

} // namespace ghoti::tests::helpers
