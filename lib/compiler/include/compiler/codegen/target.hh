#pragma once

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/fixed/vector.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/error.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/target/cpu.hh"
#include "compiler/target/options.hh"

namespace llvm {

class DataLayout;
class Module;
class TargetMachine;
class Triple;
enum class CodeGenOptLevel;

} // namespace llvm

namespace ghoti::codegen {



enum class output_type : u8 {
    OBJECT,
    EXECUTABLE,
    STATIC_LIBRARY,
    DYNAMIC_LIBRARY,
};


// Initializes all LLVM target infos, targets, target MCs, and asm printers/parsers once.
auto               initialize_all_targets() noexcept -> void;

// An architecture a linked LLVM backend generates code for, spelled as a triple's first part
struct target_arch {
    std::string name;
    std::string description;
};

// Every architecture the compiler can target, in LLVM's order
[[nodiscard]] auto available_archs() -> std::vector<target_arch>;

// Why a triple can't be built for, with the closest known name. None for a usable triple
[[nodiscard]] auto unsupported_target(std::string_view triple_str) -> stdx::option<std::string>;

// The version of the LLVM that builds code
[[nodiscard]] auto llvm_version() -> std::string_view;




// The COFF machine field of an object for `triple`
[[nodiscard]] auto coff_machine(const llvm::Triple& triple) -> u16;

[[nodiscard]] auto get_default_output_extension(
    output_type type, stdx::option<std::string_view> triple_str = stdx::none) -> std::string_view;
[[nodiscard]] auto can_emit_freestanding_entry(const llvm::Triple& triple) -> bool;
[[nodiscard]] auto to_llvm_codegen_opt_level(target::opt_level level) noexcept
    -> llvm::CodeGenOptLevel;
[[nodiscard]] auto create_target_machine(const target::target_options& options)
    -> stdx::result<stdx::box<llvm::TargetMachine>, diagnostic>;
// Gives `module` the machine's data layout and triple. On RISC-V it also records the float ABI
// as the `target-abi` flag, which the C ABI lowering and the backend both read
auto configure_module_for_target(llvm::Module& module, const llvm::TargetMachine& machine) -> void;


// Every family whose LLVM backend is linked in, in a fixed order; built once and kept
[[nodiscard]] auto cpu_feature_families()
    -> stdx::fixed::vector<gsl::not_null<const target::cpu_feature_family*>,
                           target::MAX_CPU_FEATURE_FAMILIES>;

// The family `triple`'s architecture belongs to, if ghoti knows one
[[nodiscard]] auto cpu_feature_family_of(const llvm::Triple& triple)
    -> stdx::option<const target::cpu_feature_family&>;

[[nodiscard]] auto resolve_target_cpu(const target::target_options& options)
    -> stdx::result<target::target_cpu, diagnostic>;

// The CPU models and the features of `triple_str`'s architecture, each sorted by name
[[nodiscard]] auto cpu_models_of(stdx::option<std::string_view> triple_str)
    -> stdx::result<std::vector<target::cpu_entry>, diagnostic>;
[[nodiscard]] auto cpu_features_of(stdx::option<std::string_view> triple_str)
    -> stdx::result<std::vector<target::cpu_entry>, diagnostic>;

auto emit_object_file(llvm::Module&                module,
                      llvm::TargetMachine&         target_machine,
                      const std::filesystem::path& output_path,
                      bool verify = VERIFY_MODULES) -> stdx::result<void, diagnostic>;

// Writes `module` as bitcode for the linker to optimize and compile
auto emit_lto_bitcode_file(llvm::Module&                module,
                           const llvm::TargetMachine&   target_machine,
                           const std::filesystem::path& output_path)
    -> stdx::result<void, diagnostic>;

// Lowers `module` to native assembly for `target_machine` and returns it as text.
auto emit_asm_string(llvm::Module&        module,
                     llvm::TargetMachine& target_machine,
                     bool verify = VERIFY_MODULES) -> stdx::result<std::string, diagnostic>;

} // namespace ghoti::codegen
