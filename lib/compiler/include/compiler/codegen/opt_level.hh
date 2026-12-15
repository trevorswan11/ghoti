#pragma once

#include <string>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace llvm { class TargetMachine; } // namespace llvm

namespace ghoti::codegen {

enum class opt_level : u8 {
    O0, // Default: no optimization
    O1, // Basic optimization
    O2, // Release default: balanced optimization
    O3, // Aggressive optimization
    Os, // Size optimization
    Oz, // Aggressive size optimization
};

// A distributed compiler trusts its own lowering
#ifdef GHOTI_DIST
inline constexpr bool VERIFY_MODULES{false};
#else
inline constexpr bool VERIFY_MODULES{true};
#endif

struct optimizer_options {
    llvm::TargetMachine* target_machine{nullptr};
    opt_level            level{opt_level::O0};
    bool                 verify{VERIFY_MODULES}; // Once, before any pass runs
    bool                 verify_each{false};     // Also after the pipeline and after each pass
    bool                 debug_logging{false};
    bool                 time_passes{false};
    bool                 internalize{false}; // Run InternalizePass + GlobalDCEPass first
    // Optimized as the first half of link-time optimization, which the linker finishes
    bool lto{false};
    // Whether the module carries debug info: line tables, functions and the rest
    bool debug_info{false};
    // Objects an executable's code is emitted as, a thread each. None lets the build choose
    stdx::option<u32>        codegen_units{};
    std::vector<std::string> preserved_symbols{};
};

} // namespace ghoti::codegen
