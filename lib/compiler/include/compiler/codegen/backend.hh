#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

#include <stdx/memory.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/gir/module.hh"
#include "compiler/sema/context.hh"
#include "compiler/target/options.hh"

namespace llvm {

class LLVMContext;
class Module;

} // namespace llvm

namespace ghoti::codegen {

struct optimizer_options;

// What a build produces, which decides how its GIR is pruned and lowered
enum class build_artifact : u8 {
    OBJECT,
    EXECUTABLE,
    TEST_EXECUTABLE,
    LIBRARY,
};

// Looks over a module's assembly, failing the build that asked
using asm_inspector = std::function<stdx::result<void, diagnostic>(std::string_view)>;

// Lowers an analyzed program's GIR to LLVM, then emits or links what the build produces
class backend {
  public:
    explicit backend(const sema::context& ctx) noexcept : ctx_{ctx} {}
    ~backend() = default;
    MAKE_PINNED(backend);

    // Whether a library keeps its `panic_handler`-style overrides visible (weak) for the program
    // linking it. compiler_rt's builtins never panic, so theirs would only drag in std's I/O
    auto set_library_keeps_handlers(bool keep) noexcept -> void { library_keeps_handlers_ = keep; }

    [[nodiscard]] auto emit_llvm_ir(gir::module_t&           gir_module,
                                    llvm::LLVMContext&       context,
                                    const optimizer_options& options)
        -> stdx::result<stdx::box<llvm::Module>, diagnostic>;

    // Textual LLVM IR / native assembly of `gir_module` exactly as `artifact`'s real build emits it
    [[nodiscard]] auto emit_llvm_ir_text(gir::module_t&                gir_module,
                                         const target::target_options& target_opts,
                                         const optimizer_options&      opt_options,
                                         build_artifact                artifact)
        -> stdx::result<std::string, diagnostic>;
    // LLVM bitcode of `gir_module`, from the same module `emit_llvm_ir_text` prints
    [[nodiscard]] auto emit_llvm_bc(gir::module_t&                gir_module,
                                    const target::target_options& target_opts,
                                    const optimizer_options&      opt_options,
                                    build_artifact                artifact)
        -> stdx::result<std::string, diagnostic>;
    [[nodiscard]] auto emit_asm_text(gir::module_t&                gir_module,
                                     const target::target_options& target_opts,
                                     const optimizer_options&      opt_options,
                                     build_artifact                artifact)
        -> stdx::result<std::string, diagnostic>;

    [[nodiscard]] auto emit_llvm_ir_executable(gir::module_t&           gir_module,
                                               llvm::LLVMContext&       context,
                                               const optimizer_options& options,
                                               std::string_view         user_main_name = "main")
        -> stdx::result<stdx::box<llvm::Module>, diagnostic>;
    [[nodiscard]] auto emit_llvm_ir_test_executable(gir::module_t&           gir_module,
                                                    llvm::LLVMContext&       context,
                                                    const optimizer_options& options)
        -> stdx::result<stdx::box<llvm::Module>, diagnostic>;

    [[nodiscard]] auto emit_object(gir::module_t&                gir_module,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path)
        -> stdx::result<void, diagnostic>;
    [[nodiscard]] auto emit_object(gir::module_t&                gir_module,
                                   llvm::LLVMContext&            context,
                                   const target::target_options& target_opts,
                                   const optimizer_options&      opt_options,
                                   const std::filesystem::path&  output_path)
        -> stdx::result<void, diagnostic>;

    [[nodiscard]] auto emit_executable(gir::module_t&                gir_module,
                                       const target::target_options& target_opts,
                                       const optimizer_options&      opt_options,
                                       const std::filesystem::path&  output_path,
                                       const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;
    [[nodiscard]] auto emit_executable(gir::module_t&                gir_module,
                                       llvm::LLVMContext&            context,
                                       const target::target_options& target_opts,
                                       const optimizer_options&      opt_options,
                                       const std::filesystem::path&  output_path,
                                       const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;

    [[nodiscard]] auto emit_test_executable(gir::module_t&                gir_module,
                                            const target::target_options& target_opts,
                                            const optimizer_options&      opt_options,
                                            const std::filesystem::path&  output_path,
                                            const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;
    [[nodiscard]] auto emit_test_executable(gir::module_t&                gir_module,
                                            llvm::LLVMContext&            context,
                                            const target::target_options& target_opts,
                                            const optimizer_options&      opt_options,
                                            const std::filesystem::path&  output_path,
                                            const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;

    [[nodiscard]] auto emit_static_library(gir::module_t&                gir_module,
                                           const target::target_options& target_opts,
                                           const optimizer_options&      opt_options,
                                           const std::filesystem::path&  output_path,
                                           const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;
    // The same, with `inspect` shown the assembly of the module the library is made from first
    [[nodiscard]] auto emit_inspected_static_library(gir::module_t&                gir_module,
                                                     const target::target_options& target_opts,
                                                     const optimizer_options&      opt_options,
                                                     const std::filesystem::path&  output_path,
                                                     const asm_inspector&          inspect)
        -> stdx::result<void, diagnostic>;
    [[nodiscard]] auto emit_static_library(gir::module_t&                gir_module,
                                           llvm::LLVMContext&            context,
                                           const target::target_options& target_opts,
                                           const optimizer_options&      opt_options,
                                           const std::filesystem::path&  output_path,
                                           const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;

    [[nodiscard]] auto emit_dynamic_library(gir::module_t&                gir_module,
                                            const target::target_options& target_opts,
                                            const optimizer_options&      opt_options,
                                            const std::filesystem::path&  output_path,
                                            const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;
    [[nodiscard]] auto emit_dynamic_library(gir::module_t&                gir_module,
                                            llvm::LLVMContext&            context,
                                            const target::target_options& target_opts,
                                            const optimizer_options&      opt_options,
                                            const std::filesystem::path&  output_path,
                                            const extra_linker_options&   linker_opts = {})
        -> stdx::result<void, diagnostic>;

  private:
    // Prunes, lowers, verifies, and optimizes `gir_module` the way `artifact`'s build requires
    [[nodiscard]] auto lower_artifact(gir::module_t&           gir_module,
                                      llvm::LLVMContext&       context,
                                      const optimizer_options& options,
                                      build_artifact           artifact)
        -> stdx::result<stdx::box<llvm::Module>, diagnostic>;

    [[nodiscard]] auto link_artifact(gir::module_t&                gir_module,
                                     llvm::LLVMContext&            context,
                                     const target::target_options& target_opts,
                                     const optimizer_options&      opt_options,
                                     const std::filesystem::path&  output_path,
                                     const extra_linker_options&   linker_opts,
                                     build_artifact artifact) -> stdx::result<void, diagnostic>;

  private:
    const sema::context& ctx_;
    bool                 library_keeps_handlers_{true};
};

} // namespace ghoti::codegen
