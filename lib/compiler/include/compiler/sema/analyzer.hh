#pragma once

#include <filesystem>
#include <ostream>
#include <string>
#include <string_view>

#include <stdx/arena.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/codegen/error.hh"
#include "compiler/codegen/linker.hh"
#include "compiler/gir/module.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"

namespace llvm {

class LLVMContext;
class Module;

} // namespace llvm

namespace ghoti {

namespace codegen {

struct optimizer_options;
struct target_options;

} // namespace codegen

namespace sema {

// What a build produces, which decides how its GIR is pruned and lowered
enum class build_artifact : u8 {
    OBJECT,
    EXECUTABLE,
    TEST_EXECUTABLE,
    LIBRARY,
};

// The settings and type pool a program's analysis shares, and the codegen it is built through
class analyzer {
  public:
    explicit analyzer(mod::module_manager&    modules,
                      std::ostream&           error_stream,
                      stdx::option<bool>      in_terminal,
                      codegen::target_options target_opts    = {},
                      bool                    runtime_safety = true) noexcept
        : modules_{modules}, arena_{modules.arena()}, pool_{arena_}, error_stream_{error_stream},
          in_terminal_{in_terminal}, ctx_{modules_,
                                          pool_,
                                          arena_,
                                          diagnostics{in_terminal_},
                                          error_stream_,
                                          std::move(target_opts)} {
        ctx_.runtime_safety = runtime_safety;
    }
    ~analyzer() = default;
    MAKE_MOVE_CONSTRUCTABLE_ONLY(analyzer);

    auto set_optimize_mode(optimize_mode mode) noexcept -> void { ctx_.build_mode = mode; }
    // Whether the program is being built as a test executable, for `@cfg(testing)`
    auto set_testing(bool testing) noexcept -> void { ctx_.testing = testing; }

    auto set_runtime_safety(bool enabled) noexcept -> void { ctx_.runtime_safety = enabled; }
    auto set_deprecation_policy(deprecation_policy policy) noexcept -> void {
        ctx_.deprecated_policy = policy;
    }
    // Whether a library keeps its `panic_handler`-style overrides visible (weak) for the program
    // linking it; compiler_rt's builtins never panic, so theirs would only drag in std's I/O
    auto set_library_keeps_handlers(bool keep) noexcept -> void { library_keeps_handlers_ = keep; }
    // Whether the program is built as an executable, which `std/start.gh`'s entry code joins
    auto set_entry_point(bool entry_point) noexcept -> void { entry_point_ = entry_point; }
    [[nodiscard]] auto is_entry_point() const noexcept -> bool { return entry_point_; }

    MAKE_DEDUCING_GETTER(arena);
    MAKE_DEDUCING_GETTER(pool);
    MAKE_DEDUCING_GETTER(ctx);

    [[nodiscard]] auto emit_llvm_ir(gir::module_t&                    gir_module,
                                    llvm::LLVMContext&                context,
                                    const codegen::optimizer_options& options)
        -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic>;

    // Textual LLVM IR / native assembly of `gir_module` exactly as `artifact`'s real build emits it
    [[nodiscard]] auto emit_llvm_ir_text(gir::module_t&                    gir_module,
                                         const codegen::target_options&    target_opts,
                                         const codegen::optimizer_options& opt_options,
                                         build_artifact                    artifact)
        -> stdx::result<std::string, codegen::diagnostic>;
    [[nodiscard]] auto emit_asm_text(gir::module_t&                    gir_module,
                                     const codegen::target_options&    target_opts,
                                     const codegen::optimizer_options& opt_options,
                                     build_artifact                    artifact)
        -> stdx::result<std::string, codegen::diagnostic>;

    [[nodiscard]] auto emit_llvm_ir_executable(gir::module_t&                    gir_module,
                                               llvm::LLVMContext&                context,
                                               const codegen::optimizer_options& options,
                                               std::string_view user_main_name = "main")
        -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic>;
    [[nodiscard]] auto emit_llvm_ir_test_executable(gir::module_t&                    gir_module,
                                                    llvm::LLVMContext&                context,
                                                    const codegen::optimizer_options& options)
        -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic>;

    [[nodiscard]] auto emit_object(gir::module_t&                    gir_module,
                                   const codegen::target_options&    target_opts,
                                   const codegen::optimizer_options& opt_options,
                                   const std::filesystem::path&      output_path)
        -> stdx::result<void, codegen::diagnostic>;
    [[nodiscard]] auto emit_object(gir::module_t&                    gir_module,
                                   llvm::LLVMContext&                context,
                                   const codegen::target_options&    target_opts,
                                   const codegen::optimizer_options& opt_options,
                                   const std::filesystem::path&      output_path)
        -> stdx::result<void, codegen::diagnostic>;

    [[nodiscard]] auto emit_executable(gir::module_t&                       gir_module,
                                       const codegen::target_options&       target_opts,
                                       const codegen::optimizer_options&    opt_options,
                                       const std::filesystem::path&         output_path,
                                       const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;
    [[nodiscard]] auto emit_executable(gir::module_t&                       gir_module,
                                       llvm::LLVMContext&                   context,
                                       const codegen::target_options&       target_opts,
                                       const codegen::optimizer_options&    opt_options,
                                       const std::filesystem::path&         output_path,
                                       const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;

    [[nodiscard]] auto emit_test_executable(gir::module_t&                       gir_module,
                                            const codegen::target_options&       target_opts,
                                            const codegen::optimizer_options&    opt_options,
                                            const std::filesystem::path&         output_path,
                                            const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;
    [[nodiscard]] auto emit_test_executable(gir::module_t&                       gir_module,
                                            llvm::LLVMContext&                   context,
                                            const codegen::target_options&       target_opts,
                                            const codegen::optimizer_options&    opt_options,
                                            const std::filesystem::path&         output_path,
                                            const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;

    [[nodiscard]] auto emit_static_library(gir::module_t&                       gir_module,
                                           const codegen::target_options&       target_opts,
                                           const codegen::optimizer_options&    opt_options,
                                           const std::filesystem::path&         output_path,
                                           const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;
    [[nodiscard]] auto emit_static_library(gir::module_t&                       gir_module,
                                           llvm::LLVMContext&                   context,
                                           const codegen::target_options&       target_opts,
                                           const codegen::optimizer_options&    opt_options,
                                           const std::filesystem::path&         output_path,
                                           const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;

    [[nodiscard]] auto emit_dynamic_library(gir::module_t&                       gir_module,
                                            const codegen::target_options&       target_opts,
                                            const codegen::optimizer_options&    opt_options,
                                            const std::filesystem::path&         output_path,
                                            const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;
    [[nodiscard]] auto emit_dynamic_library(gir::module_t&                       gir_module,
                                            llvm::LLVMContext&                   context,
                                            const codegen::target_options&       target_opts,
                                            const codegen::optimizer_options&    opt_options,
                                            const std::filesystem::path&         output_path,
                                            const codegen::extra_linker_options& linker_opts = {})
        -> stdx::result<void, codegen::diagnostic>;

  private:
    // Prunes, lowers, verifies, and optimizes `gir_module` the way `artifact`'s build requires
    [[nodiscard]] auto lower_artifact(gir::module_t&                    gir_module,
                                      llvm::LLVMContext&                context,
                                      const codegen::optimizer_options& options,
                                      build_artifact                    artifact)
        -> stdx::result<stdx::box<llvm::Module>, codegen::diagnostic>;

    [[nodiscard]] auto link_artifact(gir::module_t&                       gir_module,
                                     llvm::LLVMContext&                   context,
                                     const codegen::target_options&       target_opts,
                                     const codegen::optimizer_options&    opt_options,
                                     const std::filesystem::path&         output_path,
                                     const codegen::extra_linker_options& linker_opts,
                                     build_artifact                       artifact)
        -> stdx::result<void, codegen::diagnostic>;

  private:
    mod::module_manager& modules_;
    ghoti::arena&        arena_;
    type_pool            pool_;
    std::ostream&        error_stream_;
    stdx::option<bool>   in_terminal_;
    bool                 library_keeps_handlers_{true};
    bool                 entry_point_{false};

    context ctx_;
};

} // namespace sema

} // namespace ghoti
