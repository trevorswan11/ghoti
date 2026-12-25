#include "codegen/backend.hh"
#include "target/options.hh"
#include "target/triple.hh"

#include <algorithm>
#include <array>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <llvm/ADT/STLExtras.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBufferRef.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/error.hh"
#include "codegen/foreign_input.hh"
#include "codegen/linker.hh"
#include "codegen/llvm_lowering.hh"
#include "codegen/llvm_optimizer.hh"
#include "codegen/opt_level.hh"
#include "codegen/soft_f80.hh"
#include "codegen/target.hh"
#include "codegen/wide_int_arith.hh"
#include "codegen/windows_tls.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"
#include "support/env.hh"
#include "support/stack_thread.hh"
#include "support/tempfile.hh"

namespace ghoti::codegen {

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
    for (const auto fn : mod.get_functions()) {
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
    for (const auto g : mod.get_globals()) {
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

[[nodiscard]] auto with_target_machine(const optimizer_options&      opt_options,
                                       const target::target_options& target_opts,
                                       llvm::TargetMachine& target_machine) -> optimizer_options {
    optimizer_options opts{opt_options};
    opts.target_machine = &target_machine;
    if (opts.level == target::opt_level::O0 && target_opts.level != target::opt_level::O0) {
        opts.level = target_opts.level;
    }
    return opts;
}

// LTO keeps only what it sees used outside the bitcode, missing calls from asm such as `_start`'s
auto keep_exports(llvm::Module& llvm_mod, const gir::module_t& gir_module) -> void {
    std::vector<llvm::GlobalValue*> kept;
    for (const auto& name : exported_symbol_names(gir_module)) {
        if (auto* value{llvm_mod.getNamedValue(name)}; value && !value->isDeclaration()) {
            kept.emplace_back(value);
        }
    }
    llvm::appendToUsed(llvm_mod, kept);
}

// An object or an archive holds native code, which any linker reads, so neither is left to LTO
[[nodiscard]] auto native_only(optimizer_options opts) -> optimizer_options {
    opts.lto = false;
    return opts;
}

// Libraries named by `extern("lib", ...)` declarations join the ones given on the command line
[[nodiscard]] auto merged_libraries(const extra_linker_options& linker_opts,
                                    const gir::module_t& gir_module) -> std::vector<std::string> {
    std::vector<std::string> merged{linker_opts.libraries.begin(), linker_opts.libraries.end()};
    for (auto& lib : gir_module.get_required_libraries()) { merged.emplace_back(std::move(lib)); }
    return merged;
}

// What each `extern("lib", ...)` library supplies, for a Windows import library the link writes
[[nodiscard]] auto library_imports(const gir::module_t& gir_module) -> std::vector<library_import> {
    std::vector<library_import> imports;
    for (auto& [library, symbol, data] : gir_module.get_library_imports()) {
        imports.emplace_back<library_import>({std::move(library), std::move(symbol), data});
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
[[nodiscard]] auto add_compiler_rt(extra_linker_options&         linker_opts,
                                   const target::target_options& target_opts,
                                   const std::filesystem::path&  object)
    -> stdx::result<void, diagnostic> {
    if (linker_opts.builtins || !linker_opts.compiler_rt) { return {}; }
    linker_opts.builtins = TRY(
        linker_opts.compiler_rt->builder->resolve(target_opts, object, *linker_opts.compiler_rt));
    return {};
}

[[nodiscard]] auto check_freestanding_entry(const llvm::Triple& triple, std::string_view artifact)
    -> stdx::result<void, diagnostic> {
    if (can_emit_freestanding_entry(triple)) { return {}; }
    return make_codegen_err(
        fmt::format("cannot build {} for target '{}': ghoti links no C runtime on Linux and has no "
                    "freestanding entry point for the '{}' architecture (supported: {})",
                    artifact,
                    triple.str(),
                    target::normalized_target_arch(triple),
                    fmt::join(supported_archs, ", ")),
        error::UNSUPPORTED_TARGET);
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

[[nodiscard]] auto verifies(const optimizer_options& options) noexcept -> bool {
    return options.verify || options.verify_each || options.debug_logging;
}

[[nodiscard]] auto verify_and_optimize(llvm::Module& llvm_mod, const optimizer_options& options)
    -> stdx::result<void, diagnostic> {
    apply_target_features(llvm_mod, options.target_machine);
    TRY(soften_f80(llvm_mod));
    expand_wide_int_arith(llvm_mod);
    std::string              err_str;
    llvm::raw_string_ostream os{err_str};
    if (verifies(options) && llvm::verifyModule(llvm_mod, &os)) {
        return make_codegen_err(fmt::format("module verification failed: {}", err_str),
                                error::VERIFICATION_FAILED);
    }

    if (options.level != target::opt_level::O0 || options.debug_logging || options.time_passes ||
        has_always_inline(llvm_mod)) {
        llvm_optimizer optimizer{llvm_mod.getContext()};
        TRY(optimizer.optimize(llvm_mod, options));
        expand_wide_int_arith(llvm_mod);
    }
    return {};
}

// A context for one build, without value names unless logging, left unfreed at process exit
class build_context {
  public:
    explicit build_context(const optimizer_options& options) {
        context_->setDiscardValueNames(!options.debug_logging);
    }
    ~build_context() {
        if (skips_teardown()) { DISCARD(context_.release()); }
    }
    MAKE_PINNED(build_context);

    [[nodiscard]] auto get() noexcept -> llvm::LLVMContext& { return *context_; }

  private:
    stdx::box<llvm::LLVMContext> context_{stdx::make_box<llvm::LLVMContext>()};
};

// Leaves a module unfreed with its context when the process is about to exit
class module_keeper {
  public:
    explicit module_keeper(stdx::box<llvm::Module>& mod) noexcept : mod_{mod} {}
    ~module_keeper() {
        if (skips_teardown()) { DISCARD(mod_.release()); }
    }
    MAKE_PINNED(module_keeper);

  private:
    stdx::box<llvm::Module>& mod_;
};

} // namespace

auto backend::emit_llvm_ir(gir::module_t&           gir_module,
                           llvm::LLVMContext&       context,
                           const optimizer_options& options)
    -> stdx::result<stdx::box<llvm::Module>, diagnostic> {
    PROFILE_FUNCTION();
    llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    lowering.types().set_layout_seed(ctx_.target_info.layout.layout_seed);
    if (options.target_machine) {
        configure_module_for_target(lowering.module(), *options.target_machine);
    }
    if (options.debug_info) {
        lowering.enable_debug_info(options.level != target::opt_level::O0, ctx_.user_type_names);
    }
    auto llvm_mod{lowering.lower(gir_module)};
    TRY(verify_and_optimize(*llvm_mod, options));
    return llvm_mod;
}

auto backend::emit_llvm_ir_executable(gir::module_t&           gir_module,
                                      llvm::LLVMContext&       context,
                                      const optimizer_options& options,
                                      std::string_view         user_main_name)
    -> stdx::result<stdx::box<llvm::Module>, diagnostic> {
    PROFILE_FUNCTION();
    const auto effective_main_name{user_main_name == "main" && ctx_.user_main_name != "main"
                                       ? std::string_view{ctx_.user_main_name}
                                       : user_main_name};
    // `std/start.gh`'s exports call `main`
    auto roots{export_roots(gir_module)};
    roots.emplace_back(effective_main_name);
    gir_module.prune_unreachable(roots);
    llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    lowering.types().set_layout_seed(ctx_.target_info.layout.layout_seed);
    if (options.target_machine) {
        const llvm::Triple triple{options.target_machine->getTargetTriple()};
        TRY(check_freestanding_entry(triple, "an executable"));
        configure_module_for_target(lowering.module(), *options.target_machine);
    }
    if (options.debug_info) {
        lowering.enable_debug_info(options.level != target::opt_level::O0, ctx_.user_type_names);
    }
    auto llvm_mod{lowering.lower_executable(gir_module, effective_main_name)};

    optimizer_options exe_opts{options};
    exe_opts.internalize = true;
    exe_opts.preserved_symbols.emplace_back("main");
    for (auto& name : exported_symbol_names(gir_module)) {
        exe_opts.preserved_symbols.emplace_back(std::move(name));
    }
    TRY(verify_and_optimize(*llvm_mod, exe_opts));
    return llvm_mod;
}

auto backend::emit_llvm_ir_test_executable(gir::module_t&           gir_module,
                                           llvm::LLVMContext&       context,
                                           const optimizer_options& options)
    -> stdx::result<stdx::box<llvm::Module>, diagnostic> {
    PROFILE_FUNCTION();
    prune_to_test_reachable(gir_module);
    llvm_lowering lowering{context, gir_module.get_ast_module().path.string()};
    lowering.types().set_layout_seed(ctx_.target_info.layout.layout_seed);
    if (options.target_machine) {
        const llvm::Triple triple{options.target_machine->getTargetTriple()};
        TRY(check_freestanding_entry(triple, "a test executable"));
        configure_module_for_target(lowering.module(), *options.target_machine);
    }
    if (options.debug_info) {
        lowering.enable_debug_info(options.level != target::opt_level::O0, ctx_.user_type_names);
    }
    auto llvm_mod{lowering.lower_executable(gir_module, ctx_.user_main_name)};
    TRY(verify_and_optimize(*llvm_mod, options));
    return llvm_mod;
}

auto backend::lower_artifact(gir::module_t&           gir_module,
                             llvm::LLVMContext&       context,
                             const optimizer_options& options,
                             build_artifact           artifact)
    -> stdx::result<stdx::box<llvm::Module>, diagnostic> {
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

auto backend::emit_llvm_ir_text(gir::module_t&                gir_module,
                                const target::target_options& target_opts,
                                const optimizer_options&      opt_options,
                                build_artifact artifact) -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    llvm::LLVMContext context;
    auto              target_machine{TRY(create_target_machine(target_opts))};
    const auto        opts{with_target_machine(opt_options, target_opts, *target_machine)};
    const auto        llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    return llvm_lowering::to_ir_string(*llvm_mod);
}

auto backend::emit_llvm_bc(gir::module_t&                gir_module,
                           const target::target_options& target_opts,
                           const optimizer_options&      opt_options,
                           build_artifact artifact) -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    llvm::LLVMContext        context;
    auto                     target_machine{TRY(create_target_machine(target_opts))};
    const auto               opts{with_target_machine(opt_options, target_opts, *target_machine)};
    const auto               llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    std::string              bitcode;
    llvm::raw_string_ostream out{bitcode};
    llvm::WriteBitcodeToFile(*llvm_mod, out);
    out.flush();
    return bitcode;
}

auto backend::emit_asm_text(gir::module_t&                gir_module,
                            const target::target_options& target_opts,
                            const optimizer_options&      opt_options,
                            build_artifact artifact) -> stdx::result<std::string, diagnostic> {
    PROFILE_FUNCTION();
    build_context       owned{opt_options};
    auto&               context{owned.get()};
    auto                target_machine{TRY(create_target_machine(target_opts))};
    const auto          opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto                llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    const module_keeper kept{llvm_mod};
    return emit_asm_string(*llvm_mod, *target_machine, verifies(opts));
}

auto backend::emit_object(gir::module_t&                gir_module,
                          const target::target_options& target_opts,
                          const optimizer_options&      opt_options,
                          const std::filesystem::path&  output_path)
    -> stdx::result<void, diagnostic> {
    build_context owned{opt_options};
    auto&         context{owned.get()};
    return emit_object(gir_module, context, target_opts, opt_options, output_path);
}

auto backend::emit_object(gir::module_t&                gir_module,
                          llvm::LLVMContext&            context,
                          const target::target_options& target_opts,
                          const optimizer_options&      opt_options,
                          const std::filesystem::path&  output_path)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    auto       target_machine{TRY(create_target_machine(target_opts))};
    const auto opts{native_only(with_target_machine(opt_options, target_opts, *target_machine))};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::OBJECT))};
    add_windows_tls_directory(*llvm_mod);
    const module_keeper kept{llvm_mod};
    return emit_object_file(*llvm_mod, *target_machine, output_path, verifies(opts));
}

auto backend::emit_test_executable(gir::module_t&                gir_module,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path,
                                   const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    build_context owned{opt_options};
    auto&         context{owned.get()};
    return emit_test_executable(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto backend::emit_test_executable(gir::module_t&                gir_module,
                                   llvm::LLVMContext&            context,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path,
                                   const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    return link_artifact(gir_module,
                         context,
                         target_opts,
                         opt_options,
                         output_path,
                         linker_opts,
                         build_artifact::TEST_EXECUTABLE);
}

auto backend::emit_executable(gir::module_t&                gir_module,
                              const target::target_options& target_opts,
                              const optimizer_options&      opt_options,
                              const std::filesystem::path&  output_path,
                              const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    build_context owned{opt_options};
    auto&         context{owned.get()};
    return emit_executable(gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto backend::emit_executable(gir::module_t&                gir_module,
                              llvm::LLVMContext&            context,
                              const target::target_options& target_opts,
                              const optimizer_options&      opt_options,
                              const std::filesystem::path&  output_path,
                              const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    return link_artifact(gir_module,
                         context,
                         target_opts,
                         opt_options,
                         output_path,
                         linker_opts,
                         build_artifact::EXECUTABLE);
}

auto backend::emit_static_library(gir::module_t&                gir_module,
                                  const target::target_options& target_opts,
                                  const optimizer_options&      opt_options,
                                  const std::filesystem::path&  output_path,
                                  const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    build_context owned{opt_options};
    auto&         context{owned.get()};
    return emit_static_library(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto backend::emit_static_library(gir::module_t&                gir_module,
                                  llvm::LLVMContext&            context,
                                  const target::target_options& target_opts,
                                  const optimizer_options&      opt_options,
                                  const std::filesystem::path&  output_path,
                                  const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    auto       target_machine{TRY(create_target_machine(target_opts))};
    const auto opts{native_only(with_target_machine(opt_options, target_opts, *target_machine))};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::LIBRARY))};
    add_windows_tls_directory(*llvm_mod);
    const module_keeper kept{llvm_mod};
    const auto          temp_obj_path{make_tmp_obj(output_path)};
    TRY(emit_object_file(*llvm_mod, *target_machine, temp_obj_path, verifies(opts)));

    std::vector<std::filesystem::path> objects;
    objects.reserve(linker_opts.objects.size() + 1);
    objects.emplace_back(temp_obj_path);
    for (const auto& obj : linker_opts.objects) { objects.emplace_back(obj); }
    return create_static_library(output_path, objects, target_opts);
}

auto backend::emit_inspected_static_library(gir::module_t&                gir_module,
                                            const target::target_options& target_opts,
                                            const optimizer_options&      opt_options,
                                            const std::filesystem::path&  output_path,
                                            const asm_inspector&          inspect)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    build_context owned{opt_options};
    auto&         context{owned.get()};
    auto          target_machine{TRY(create_target_machine(target_opts))};
    const auto    opts{native_only(with_target_machine(opt_options, target_opts, *target_machine))};
    auto          llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::LIBRARY))};
    add_windows_tls_directory(*llvm_mod);
    const module_keeper kept{llvm_mod};
    {
        // Emission rewrites the module it is given, so the assembly comes from a copy
        const auto copy{llvm::CloneModule(*llvm_mod)};
        TRY(inspect(TRY(emit_asm_string(*copy, *target_machine, verifies(opts)))));
    }
    const auto temp_obj_path{make_tmp_obj(output_path)};
    TRY(emit_object_file(*llvm_mod, *target_machine, temp_obj_path, verifies(opts)));
    std::vector<std::filesystem::path> objects;
    objects.emplace_back(temp_obj_path);
    return create_static_library(output_path, objects, target_opts);
}

auto backend::emit_dynamic_library(gir::module_t&                gir_module,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path,
                                   const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    build_context owned{opt_options};
    auto&         context{owned.get()};
    return emit_dynamic_library(
        gir_module, context, target_opts, opt_options, output_path, linker_opts);
}

auto backend::emit_dynamic_library(gir::module_t&                gir_module,
                                   llvm::LLVMContext&            context,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path,
                                   const extra_linker_options&   linker_opts)
    -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    if (target_opts.reloc != target::reloc_model::PIC_) {
        return make_codegen_err("Dynamic libraries require PIC relocation mode enabled",
                                error::ILLEGAL_DYLIB_RELOC_MODE);
    }
    auto       target_machine{TRY(create_target_machine(target_opts))};
    const auto opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto       llvm_mod{TRY(lower_artifact(gir_module, context, opts, build_artifact::LIBRARY))};
    const module_keeper kept{llvm_mod};
    if (target_machine->getTargetTriple().isOSBinFormatCOFF()) { mark_dll_exports(*llvm_mod); }
    const auto temp_obj_path{make_tmp_obj(output_path)};
    if (opts.lto) {
        keep_exports(*llvm_mod, gir_module);
        TRY(emit_lto_bitcode_file(*llvm_mod, *target_machine, temp_obj_path.path));
    } else {
        TRY(emit_object_file(*llvm_mod, *target_machine, temp_obj_path, verifies(opts)));
    }
    auto       libraries{merged_libraries(linker_opts, gir_module)};
    const auto imports{library_imports(gir_module)};
    auto       effective_linker_opts{linker_opts};
    effective_linker_opts.libraries = libraries;
    effective_linker_opts.imports   = imports;
    effective_linker_opts.lto       = linker_opts.lto || opts.lto;
    if (!opts.lto) { TRY(add_compiler_rt(effective_linker_opts, target_opts, temp_obj_path)); }
    TRY(add_input_compiler_rt(effective_linker_opts, target_opts, linker_opts.objects));
    return link_dynamic_library(temp_obj_path, output_path, target_opts, effective_linker_opts);
}

namespace {

// Splitting a module costs a copy and a round trip through bitcode, which this much code repays
constexpr usize FUNCTIONS_PER_UNIT{256};
constexpr u32   MAX_DEFAULT_UNITS{8};

[[nodiscard]] auto unit_count(const llvm::Module& mod, const optimizer_options& options) -> u32 {
    const auto defined{static_cast<usize>(
        std::ranges::count_if(mod, [](const llvm::Function& fn) { return !fn.isDeclaration(); }))};
    const auto useful{static_cast<u32>(std::max<usize>(1, defined / FUNCTIONS_PER_UNIT))};
    // A count that was asked for is kept, down to a function a unit
    if (options.codegen_units) {
        return std::clamp<u32>(
            *options.codegen_units, 1, static_cast<u32>(std::max<usize>(1, defined)));
    }
    // Optimized code keeps to one unit unless asked, so its output never depends on the machine
    if (options.level != target::opt_level::O0) { return 1; }
    const auto threads{std::clamp<u32>(std::thread::hardware_concurrency(), 1, MAX_DEFAULT_UNITS)};
    return std::min(useful, threads);
}

// A constant no one can tell apart by address, which each unit that reads it keeps a copy of
[[nodiscard]] auto is_shared_constant(const llvm::GlobalVariable& global) -> bool {
    return global.isConstant() && global.hasLocalLinkage() && global.hasGlobalUnnamedAddr() &&
           !global.hasComdat();
}

// Each defined function's unit, in module order: runs of about equal size
[[nodiscard]] auto assign_units(const llvm::Module& mod, u32 units) -> std::vector<u32> {
    std::vector<usize> sizes;
    usize              total{0};
    for (const auto& fn : mod) {
        if (fn.isDeclaration()) { continue; }
        total += sizes.emplace_back(fn.getInstructionCount() + 1);
    }
    std::vector<u32> owners;
    owners.reserve(sizes.size());
    usize seen{0};
    for (const auto size : sizes) {
        owners.emplace_back(static_cast<u32>(std::min<usize>(units - 1, seen * units / total)));
        seen += size;
    }
    return owners;
}

// Whether nothing in `mod` ties two definitions together in a way a per-function split breaks
[[nodiscard]] auto can_split(const llvm::Module& mod) -> bool {
    if (!mod.alias_empty() || !mod.ifunc_empty()) { return false; }
    return std::ranges::none_of(mod, [](const llvm::Function& fn) { return fn.hasComdat(); });
}

// Local definitions become hidden externals other units can name; copied constants stay local
auto share_locals(llvm::Module& mod) -> void {
    usize unnamed{0};
    for (auto& global : mod.global_objects()) {
        if (global.isDeclaration() || !global.hasLocalLinkage()) { continue; }
        if (const auto* variable{llvm::dyn_cast<llvm::GlobalVariable>(&global)};
            variable && is_shared_constant(*variable)) {
            continue;
        }
        if (!global.hasName()) { global.setName(fmt::format("__ghoti_unit_local.{}", unnamed++)); }
        global.setLinkage(llvm::GlobalValue::ExternalLinkage);
        global.setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
}

// Emits to `path` one unit's functions, the variables if it is the first, and the constants read
[[nodiscard]] auto emit_unit(std::string_view              bitcode,
                             gsl::span<const u32>          owners,
                             u32                           unit,
                             const target::target_options& target_opts,
                             const std::filesystem::path&  path,
                             bool verify) -> stdx::result<void, diagnostic> {
    PROFILE_FUNCTION();
    const auto unreadable{[](llvm::Error failed) {
        return make_codegen_err(
            fmt::format("could not read back a code unit: {}", llvm::toString(std::move(failed))),
            error::OBJECT_EMISSION_FAILED);
    }};

    llvm::LLVMContext context;
    context.setDiscardValueNames(true);
    auto read{llvm::getLazyBitcodeModule(llvm::MemoryBufferRef{bitcode, "unit"}, context)};
    if (!read) { return unreadable(read.takeError()); }
    auto& mod{**read};

    // Only this unit's functions have their bodies read at all
    usize index{0};
    for (auto& fn : mod) {
        if (fn.isDeclaration()) { continue; }
        if (owners[index++] != unit) {
            fn.deleteBody();
            continue;
        }
        if (auto failed{fn.materialize()}) { return unreadable(std::move(failed)); }
    }
    if (auto failed{mod.materializeAll()}) { return unreadable(std::move(failed)); }

    for (auto& global : llvm::make_early_inc_range(mod.globals())) {
        if (global.isDeclaration() || is_shared_constant(global) || unit == 0) { continue; }
        // A list the linker joins has no declaration, and belongs to the first unit whole
        if (global.hasAppendingLinkage()) {
            global.eraseFromParent();
            continue;
        }
        global.setInitializer(nullptr);
        global.setLinkage(llvm::GlobalValue::ExternalLinkage);
        global.setComdat(nullptr);
    }

    // A constant nothing here reads is dropped, which may leave another it pointed at unread
    for (bool dropped{true}; dropped;) {
        dropped = false;
        for (auto& global : llvm::make_early_inc_range(mod.globals())) {
            if (!is_shared_constant(global)) { continue; }
            global.removeDeadConstantUsers();
            if (global.use_empty()) {
                global.eraseFromParent();
                dropped = true;
            }
        }
    }

    auto target_machine{TRY(create_target_machine(target_opts))};
    return emit_object_file(mod, *target_machine, path, verify);
}

// Emits `mod` to `first`, or as units to `first` and the returned objects, which link as one
[[nodiscard]] auto emit_units(llvm::Module&                 mod,
                              llvm::TargetMachine&          target_machine,
                              const target::target_options& target_opts,
                              const optimizer_options&      options,
                              const tempfile&               first)
    -> stdx::result<std::vector<stdx::box<tempfile>>, diagnostic> {
    const auto units{can_split(mod) ? unit_count(mod, options) : 1U};
    if (units == 1) {
        TRY(emit_object_file(mod, target_machine, first, verifies(options)));
        return std::vector<stdx::box<tempfile>>{};
    }

    PROFILE_SCOPE("Emit code units");
    std::vector<stdx::box<tempfile>>   rest;
    std::vector<std::filesystem::path> paths{first.path};
    for (u32 i{1}; i < units; ++i) {
        auto path{first.path};
        path.replace_extension(fmt::format(".{}.o", i));
        paths.emplace_back(rest.emplace_back(stdx::make_box<tempfile>(std::in_place, path))->path);
    }

    // The module is written once, and each thread reads only what its unit needs of it
    share_locals(mod);
    const auto  owners{assign_units(mod, units)};
    std::string bitcode;
    {
        llvm::raw_string_ostream out{bitcode};
        llvm::WriteBitcodeToFile(mod, out);
    }

    std::vector<stdx::result<void, diagnostic>> outcomes(units);
    {
        std::vector<stdx::box<stack_thread>> threads;
        for (u32 unit{0}; unit < units; ++unit) {
            threads.emplace_back(stdx::make_box<stack_thread>([&, unit](const std::stop_token&) {
                outcomes[unit] =
                    emit_unit(bitcode, owners, unit, target_opts, paths[unit], verifies(options));
            }));
        }
    }
    // The first unit to fail speaks for the build, whichever thread finished first
    for (auto& outcome : outcomes) { TRY(std::move(outcome)); }
    return rest;
}

} // namespace

auto backend::link_artifact(gir::module_t&                gir_module,
                            llvm::LLVMContext&            context,
                            const target::target_options& target_opts,
                            const optimizer_options&      opt_options,
                            const std::filesystem::path&  output_path,
                            const extra_linker_options&   linker_opts,
                            build_artifact artifact) -> stdx::result<void, diagnostic> {
    auto                target_machine{TRY(create_target_machine(target_opts))};
    const auto          opts{with_target_machine(opt_options, target_opts, *target_machine)};
    auto                llvm_mod{TRY(lower_artifact(gir_module, context, opts, artifact))};
    const module_keeper kept{llvm_mod};
    const auto          temp_obj_path{make_tmp_obj(output_path)};
    std::vector<stdx::box<tempfile>> more;
    if (opts.lto) {
        keep_exports(*llvm_mod, gir_module);
        TRY(emit_lto_bitcode_file(*llvm_mod, *target_machine, temp_obj_path.path));
    } else {
        more = TRY(emit_units(*llvm_mod, *target_machine, target_opts, opts, temp_obj_path));
    }

    auto       libraries{merged_libraries(linker_opts, gir_module)};
    const auto imports{library_imports(gir_module)};
    auto       effective_linker_opts{linker_opts};
    effective_linker_opts.libraries = libraries;
    effective_linker_opts.imports   = imports;
    effective_linker_opts.lto       = linker_opts.lto || opts.lto;

    // The other units link like objects the build was handed, and any may call a builtin
    std::vector<std::filesystem::path> objects{linker_opts.objects.begin(),
                                               linker_opts.objects.end()};
    if (!opts.lto) { TRY(add_compiler_rt(effective_linker_opts, target_opts, temp_obj_path)); }
    std::vector<std::filesystem::path> units;
    for (const auto& unit : more) {
        TRY(add_compiler_rt(effective_linker_opts, target_opts, unit->path));
        objects.emplace_back(unit->path);
        units.emplace_back(unit->path);
    }
    TRY(add_input_compiler_rt(effective_linker_opts, target_opts, linker_opts.objects));
    effective_linker_opts.objects = objects;
    effective_linker_opts.units   = units;
    return link_executable(temp_obj_path, output_path, target_opts, effective_linker_opts);
}

} // namespace ghoti::codegen
