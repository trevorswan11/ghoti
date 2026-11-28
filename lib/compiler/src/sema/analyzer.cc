#include "compiler/sema/analyzer.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/codegen/llvm_lowering.hh"
#include "compiler/codegen/llvm_optimizer.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/soft_f80.hh"
#include "compiler/codegen/target.hh"
#include "compiler/codegen/wide_int_arith.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/module.hh"
#include "compiler/module/module.hh"
#include "compiler/runtime/compiler_rt.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "support/diagnostic.hh"
#include "support/tempfile.hh"

namespace ghoti::sema {

namespace {

[[nodiscard]] auto make_tmp_obj(const std::filesystem::path& path) -> tempfile {
    auto temp_obj_path{path};
    temp_obj_path.replace_extension(".tmp.o");
    return tempfile{std::in_place, temp_obj_path};
}

[[nodiscard]] auto export_roots(const gir::module_t& mod) -> std::vector<std::string_view> {
    std::vector<std::string_view> roots;
    for (const auto fn : mod.get_functions()) {
        if (fn->get_linkage() == gir::linkage::EXPORT) { roots.emplace_back(fn->get_name()); }
    }
    for (const auto g : mod.get_globals()) {
        if (g->linkage == gir::linkage::EXPORT) { roots.emplace_back(g->name); }
    }
    return roots;
}

// A library's interface is what it exports; everything else it holds (its copy of `std`, say)
// stays internal so it can't collide with the program's own. A `panic_handler` / `assert_handler`
// override stays visible but weak, since the program linking it defines its own that must win,
// unless `keep_handlers` is off
auto internalize_library(gir::module_t& mod, bool keep_handlers) -> void {
    constexpr std::array handlers{std::string_view{"panic_handler"},
                                  std::string_view{"assert_handler"},
                                  std::string_view{"expect_handler"},
                                  std::string_view{"require_handler"},
                                  std::string_view{"skip_handler"}};
    for (auto fn : mod.get_functions()) {
        if (fn->get_linkage() == gir::linkage::INTERNAL) { continue; }
        const auto symbol{fn->get_link_name().empty() ? fn->get_name() : fn->get_link_name()};
        const bool handler{std::ranges::contains(handlers, symbol)};
        if (keep_handlers && handler) {
            fn->set_weak(true);
        } else if (fn->get_linkage() == gir::linkage::PUBLIC ||
                   (handler && fn->get_linkage() == gir::linkage::EXPORT)) {
            fn->set_linkage(gir::linkage::INTERNAL);
        }
    }
    for (auto g : mod.get_globals()) {
        if (g->linkage == gir::linkage::PUBLIC) { g->linkage = gir::linkage::INTERNAL; }
    }
}

constexpr std::array supported_archs{
    "x86_64",
    "aarch64",
    "riscv32",
    "riscv64",
    "arm",
    "thumb",
    "loongarch64",
};

auto prune_to_test_reachable(gir::module_t& gir_module) -> void {
    std::vector<std::string_view> roots;
    for (const auto fn : gir_module.get_test_functions()) { roots.emplace_back(fn->get_name()); }
    // `std/start.gh`'s exports run the tests, through the `test_runner` it picks
    for (const auto root : export_roots(gir_module)) { roots.emplace_back(root); }
    roots.emplace_back("expect_handler");
    roots.emplace_back("require_handler");
    roots.emplace_back("skip_handler");
    gir_module.prune_unreachable(roots);
}

// The LLVM-level names of every `export` function and global, which must survive internalizing
[[nodiscard]] auto exported_symbol_names(const gir::module_t& mod) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const auto fn : mod.get_functions()) {
        if (fn->get_linkage() != gir::linkage::EXPORT) { continue; }
        names.emplace_back(fn->get_link_name().empty() ? fn->get_name() : fn->get_link_name());
    }
    for (const auto g : mod.get_globals()) {
        if (g->linkage == gir::linkage::EXPORT) {
            names.emplace_back(g->link_name.empty() ? g->name : g->link_name);
        }
    }
    return names;
}

[[nodiscard]] auto with_target_machine(const codegen::optimizer_options& opt_options,
                                       const codegen::target_options&    target_opts,
                                       llvm::TargetMachine&              target_machine)
    -> codegen::optimizer_options {
    codegen::optimizer_options opts{opt_options};
    opts.target_machine = &target_machine;
    if (opts.level == codegen::opt_level::O0 && target_opts.level != codegen::opt_level::O0) {
        opts.level = target_opts.level;
    }
    return opts;
}

// Libraries named by `extern("lib", ...)` declarations join the ones given on the command line
[[nodiscard]] auto merged_libraries(const codegen::extra_linker_options& linker_opts,
                                    const gir::module_t& gir_module) -> std::vector<std::string> {
    std::vector<std::string> merged{linker_opts.libraries.begin(), linker_opts.libraries.end()};
    for (auto& lib : gir_module.get_required_libraries()) { merged.emplace_back(std::move(lib)); }
    return merged;
}

// What each `extern("lib", ...)` library supplies, for a Windows import library the link writes
[[nodiscard]] auto library_imports(const gir::module_t& gir_module)
    -> std::vector<codegen::library_import> {
    std::vector<codegen::library_import> imports;
    for (auto& [library, symbol, data] : gir_module.get_library_imports()) {
        imports.emplace_back<codegen::library_import>(
            {std::move(library), std::move(symbol), data});
    }
    return imports;
}

// A DLL exports only what is marked `dllexport`, so mark what an ELF or Mach-O shared library
// would export: every defined, externally linked symbol that isn't `@[visibility(.hidden)]`
auto mark_dll_exports(llvm::Module& llvm_mod) -> void {
    const auto mark{[](llvm::GlobalValue& value) {
        if (value.isDeclaration() || value.hasLocalLinkage() || !value.hasDefaultVisibility()) {
            return;
        }
        // LLVM's own bookkeeping arrays (`llvm.used`, ...) aren't symbols
        if (value.hasAppendingLinkage() || value.getName().starts_with("llvm.")) { return; }
        value.setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
    }};
    for (auto& fn : llvm_mod) { mark(fn); }
    for (auto& global : llvm_mod.globals()) { mark(global); }
}

// Builds the compiler builtins archive when the object calls into it and none was given
[[nodiscard]] auto add_compiler_rt(codegen::extra_linker_options& linker_opts,
                                   const codegen::target_options& target_opts,
                                   const std::filesystem::path&   object)
    -> stdx::result<void, codegen::diagnostic> {
    if (linker_opts.builtins || !linker_opts.compiler_rt) { return {}; }
    linker_opts.builtins =
        TRY(runtime::resolve_compiler_rt(target_opts, object, *linker_opts.compiler_rt));
    return {};
}

[[nodiscard]] auto check_freestanding_entry(const llvm::Triple& triple, std::string_view artifact)
    -> stdx::result<void, codegen::diagnostic> {
    if (codegen::can_emit_freestanding_entry(triple)) { return {}; }
    return codegen::make_codegen_err(
        fmt::format("cannot build {} for target '{}': ghoti links no C runtime on Linux and has no "
                    "freestanding entry point for the '{}' architecture (supported: {})",
                    artifact,
                    triple.str(),
                    codegen::normalized_target_arch(triple),
                    fmt::join(supported_archs, ", ")),
        codegen::error::UNSUPPORTED_TARGET);
}

// `@[inline(.always)]` is honored even at -O0, where only the always-inliner runs
[[nodiscard]] auto has_always_inline(const llvm::Module& llvm_mod) -> bool {
    return std::ranges::any_of(llvm_mod, [](const llvm::Function& fn) {
        if (fn.hasFnAttribute(llvm::Attribute::AlwaysInline)) { return true; }
        // `@call(.always_inline, ...)` marks the call site, not the function
        for (const auto& block : fn) {
            for (const auto& inst : block) {
                const auto* call{llvm::dyn_cast<llvm::CallBase>(&inst)};
                if (call && call->hasFnAttr(llvm::Attribute::AlwaysInline)) { return true; }
            }
        }
        return false;
    });
}

// LLVM's `target-features` replaces the target's whole feature string for a function, so an
// `@[target_features(...)]` function gets the target's features with its own added on
auto apply_target_features(llvm::Module& llvm_mod, const llvm::TargetMachine* target_machine)
    -> void {
    const auto base{target_machine ? target_machine->getTargetFeatureString().str()
                                   : std::string{}};
    for (auto& fn : llvm_mod) {
        if (!fn.hasFnAttribute("ghoti-target-features")) { continue; }
        const auto extra{fn.getFnAttribute("ghoti-target-features").getValueAsString().str()};
        fn.removeFnAttr("ghoti-target-features");
        fn.addFnAttr("target-features", base.empty() ? extra : fmt::format("{},{}", base, extra));
        if (target_machine) { fn.addFnAttr("target-cpu", target_machine->getTargetCPU()); }
    }
}

[[nodiscard]] auto verify_and_optimize(llvm::Module&                     llvm_mod,
                                       const codegen::optimizer_options& options)
    -> stdx::result<void, codegen::diagnostic> {
    apply_target_features(llvm_mod, options.target_machine);
    TRY(codegen::soften_f80(llvm_mod));
    codegen::expand_wide_int_arith(llvm_mod);
    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    if (llvm::verifyModule(llvm_mod, &os)) {
        return codegen::make_codegen_err(err_str, codegen::error::VERIFICATION_FAILED);
    }

    if (options.level != codegen::opt_level::O0 || options.debug_logging || options.time_passes ||
        has_always_inline(llvm_mod)) {
        codegen::llvm_optimizer optimizer{llvm_mod.getContext()};
        TRY(optimizer.optimize(llvm_mod, options));
        codegen::expand_wide_int_arith(llvm_mod);
    }
    return {};
}

} // namespace

auto analyzer::emit_llvm_ir(gir::module_t&                    gir_module,
                            llvm::LLVMContext&                context,
                            const codegen::optimizer_options& options)
    -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic> {
    PROFILE_FUNCTION();
    codegen::llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    if (options.target_machine) {
        codegen::configure_module_for_target(lowering.module(), *options.target_machine);
    }
    auto llvm_mod{lowering.lower(gir_module)};
    TRY(verify_and_optimize(*llvm_mod, options));
    return llvm_mod;
}

auto analyzer::emit_llvm_ir_executable(gir::module_t&                    gir_module,
                                       llvm::LLVMContext&                context,
                                       const codegen::optimizer_options& options,
                                       std::string_view                  user_main_name)
    -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic> {
    PROFILE_FUNCTION();
    const auto effective_main_name{user_main_name == "main" && ctx_.user_main_name != "main"
                                       ? std::string_view{ctx_.user_main_name}
                                       : user_main_name};
    // `std/start.gh`'s exports call `main`
    auto roots{export_roots(gir_module)};
    roots.emplace_back(effective_main_name);
    gir_module.prune_unreachable(roots);
    codegen::llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    if (options.target_machine) {
        const llvm::Triple triple{options.target_machine->getTargetTriple()};
        TRY(check_freestanding_entry(triple, "an executable"));
        codegen::configure_module_for_target(lowering.module(), *options.target_machine);
    }
    auto llvm_mod{lowering.lower_executable(gir_module, effective_main_name)};

    codegen::optimizer_options exe_opts{options};
    exe_opts.internalize = true;
    exe_opts.preserved_symbols.emplace_back("main");
    for (auto& name : exported_symbol_names(gir_module)) {
        exe_opts.preserved_symbols.emplace_back(std::move(name));
    }
    TRY(verify_and_optimize(*llvm_mod, exe_opts));
    return llvm_mod;
}

auto analyzer::emit_llvm_ir_test_executable(gir::module_t&                    gir_module,
                                            llvm::LLVMContext&                context,
                                            const codegen::optimizer_options& options)
    -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic> {
    PROFILE_FUNCTION();
    prune_to_test_reachable(gir_module);
    codegen::llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    if (options.target_machine) {
        const llvm::Triple triple{options.target_machine->getTargetTriple()};
        TRY(check_freestanding_entry(triple, "a test executable"));
        codegen::configure_module_for_target(lowering.module(), *options.target_machine);
    }
    auto llvm_mod{lowering.lower_test_executable(gir_module, ctx_.user_main_name)};
    TRY(verify_and_optimize(*llvm_mod, options));
    return llvm_mod;
}

auto analyzer::lower_artifact(gir::module_t&                    gir_module,
                              llvm::LLVMContext&                context,
                              const codegen::optimizer_options& options,
                              build_artifact                    artifact)
    -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic> {
    switch (artifact) {
    case build_artifact::EXECUTABLE: return emit_llvm_ir_executable(gir_module, context, options);
    case build_artifact::TEST_EXECUTABLE:
        return emit_llvm_ir_test_executable(gir_module, context, options);
    case build_artifact::LIBRARY:
        gir_module.prune_unreachable(export_roots(gir_module));
        internalize_library(gir_module, library_keeps_handlers_);
        break;
    case build_artifact::OBJECT: gir_module.prune_unreachable({}); break;
    }
    return emit_llvm_ir(gir_module, context, options);
}

auto analyzer::emit_llvm_ir_text(gir::module_t&                    gir_module,
                                 const codegen::target_options&    target_opts,
                                 const codegen::optimizer_options& opt_options,
                                 build_artifact                    artifact)
    -> stdx::result<std::string, codegen::diagnostic> {
    PROFILE_FUNCTION();
    llvm::LLVMContext context;
    auto              target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto        opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto              llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    return codegen::llvm_lowering::to_ir_string(*llvm_mod);
}

auto analyzer::emit_asm_text(gir::module_t&                    gir_module,
                             const codegen::target_options&    target_opts,
                             const codegen::optimizer_options& opt_options,
                             build_artifact                    artifact)
    -> stdx::result<std::string, codegen::diagnostic> {
    PROFILE_FUNCTION();
    llvm::LLVMContext context;
    auto              target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto        opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto              llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    return codegen::emit_asm_string(*llvm_mod, *target_machine);
}

auto analyzer::emit_object(gir::module_t&                    gir_module,
                           const codegen::target_options&    target_opts,
                           const codegen::optimizer_options& opt_options,
                           const std::filesystem::path&      output_path)
    -> stdx::result<void, codegen::diagnostic> {
    llvm::LLVMContext context;
    return emit_object(gir_module, context, target_opts, opt_options, output_path);
}

auto analyzer::emit_object(gir::module_t&                    gir_module,
                           llvm::LLVMContext&                context,
                           const codegen::target_options&    target_opts,
                           const codegen::optimizer_options& opt_options,
                           const std::filesystem::path&      output_path)
    -> stdx::result<void, codegen::diagnostic> {
    PROFILE_FUNCTION();
    auto       target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::OBJECT))};
    return codegen::emit_object_file(*llvm_mod, *target_machine, output_path);
}

auto analyzer::emit_test_executable(gir::module_t&                       gir_module,
                                    const codegen::target_options&       target_opts,
                                    const codegen::optimizer_options&    opt_options,
                                    const std::filesystem::path&         output_path,
                                    const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    llvm::LLVMContext context;
    return emit_test_executable(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto analyzer::emit_test_executable(gir::module_t&                       gir_module,
                                    llvm::LLVMContext&                   context,
                                    const codegen::target_options&       target_opts,
                                    const codegen::optimizer_options&    opt_options,
                                    const std::filesystem::path&         output_path,
                                    const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    PROFILE_FUNCTION();
    return link_artifact(gir_module,
                         context,
                         target_opts,
                         opt_options,
                         output_path,
                         linker_opts,
                         build_artifact::TEST_EXECUTABLE);
}

auto analyzer::emit_executable(gir::module_t&                       gir_module,
                               const codegen::target_options&       target_opts,
                               const codegen::optimizer_options&    opt_options,
                               const std::filesystem::path&         output_path,
                               const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    llvm::LLVMContext context;
    return emit_executable(gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto analyzer::emit_executable(gir::module_t&                       gir_module,
                               llvm::LLVMContext&                   context,
                               const codegen::target_options&       target_opts,
                               const codegen::optimizer_options&    opt_options,
                               const std::filesystem::path&         output_path,
                               const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    PROFILE_FUNCTION();
    return link_artifact(gir_module,
                         context,
                         target_opts,
                         opt_options,
                         output_path,
                         linker_opts,
                         build_artifact::EXECUTABLE);
}

auto analyzer::emit_static_library(gir::module_t&                       gir_module,
                                   const codegen::target_options&       target_opts,
                                   const codegen::optimizer_options&    opt_options,
                                   const std::filesystem::path&         output_path,
                                   const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    llvm::LLVMContext context;
    return emit_static_library(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto analyzer::emit_static_library(gir::module_t&                       gir_module,
                                   llvm::LLVMContext&                   context,
                                   const codegen::target_options&       target_opts,
                                   const codegen::optimizer_options&    opt_options,
                                   const std::filesystem::path&         output_path,
                                   const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    PROFILE_FUNCTION();
    auto       target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::LIBRARY))};
    const auto temp_obj_path{make_tmp_obj(output_path)};
    TRY(codegen::emit_object_file(*llvm_mod, *target_machine, temp_obj_path));

    std::vector<std::filesystem::path> objects;
    objects.reserve(linker_opts.objects.size() + 1);
    objects.emplace_back(temp_obj_path);
    for (const auto& obj : linker_opts.objects) { objects.emplace_back(obj); }
    return codegen::create_static_library(output_path, objects, target_opts);
}

auto analyzer::emit_dynamic_library(gir::module_t&                       gir_module,
                                    const codegen::target_options&       target_opts,
                                    const codegen::optimizer_options&    opt_options,
                                    const std::filesystem::path&         output_path,
                                    const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    llvm::LLVMContext context;
    return emit_dynamic_library(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto analyzer::emit_dynamic_library(gir::module_t&                       gir_module,
                                    llvm::LLVMContext&                   context,
                                    const codegen::target_options&       target_opts,
                                    const codegen::optimizer_options&    opt_options,
                                    const std::filesystem::path&         output_path,
                                    const codegen::extra_linker_options& linker_opts)
    -> stdx::result<void, codegen::diagnostic> {
    PROFILE_FUNCTION();
    if (target_opts.reloc != codegen::reloc_model::PIC_) {
        return codegen::make_codegen_err("Dynamic libraries require PIC relocation mode enabled",
                                         codegen::error::ILLEGAL_DYLIB_RELOC_MODE);
    }
    auto       target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::LIBRARY))};
    if (target_machine->getTargetTriple().isOSBinFormatCOFF()) { mark_dll_exports(*llvm_mod); }
    const auto temp_obj_path{make_tmp_obj(output_path)};
    TRY(codegen::emit_object_file(*llvm_mod, *target_machine, temp_obj_path));
    auto       libraries{merged_libraries(linker_opts, gir_module)};
    const auto imports{library_imports(gir_module)};
    auto       effective_linker_opts{linker_opts};
    effective_linker_opts.libraries = libraries;
    effective_linker_opts.imports   = imports;
    TRY(add_compiler_rt(effective_linker_opts, target_opts, temp_obj_path));
    return codegen::link_dynamic_library(
        temp_obj_path, output_path, target_opts, effective_linker_opts);
}

auto analyzer::link_artifact(gir::module_t&                       gir_module,
                             llvm::LLVMContext&                   context,
                             const codegen::target_options&       target_opts,
                             const codegen::optimizer_options&    opt_options,
                             const std::filesystem::path&         output_path,
                             const codegen::extra_linker_options& linker_opts,
                             build_artifact artifact) -> stdx::result<void, codegen::diagnostic> {
    auto       target_machine{TRY(codegen::create_target_machine(target_opts))};
    const auto opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    const auto temp_obj_path{make_tmp_obj(output_path)};
    TRY(codegen::emit_object_file(*llvm_mod, *target_machine, temp_obj_path));

    auto       libraries{merged_libraries(linker_opts, gir_module)};
    const auto imports{library_imports(gir_module)};
    auto       effective_linker_opts{linker_opts};
    effective_linker_opts.libraries = libraries;
    effective_linker_opts.imports   = imports;
    TRY(add_compiler_rt(effective_linker_opts, target_opts, temp_obj_path));
    return codegen::link_executable(temp_obj_path, output_path, target_opts, effective_linker_opts);
}

} // namespace ghoti::sema
