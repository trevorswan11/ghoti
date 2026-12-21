#pragma once

#include <string>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/target/options.hh"

namespace llvm { class TargetMachine; } // namespace llvm

namespace ghoti::codegen {


// A distributed compiler trusts its own lowering
#ifdef GHOTI_DIST
inline constexpr bool VERIFY_MODULES{false};
#else
inline constexpr bool VERIFY_MODULES{true};
#endif

struct optimizer_options {
    llvm::TargetMachine* target_machine{nullptr};
    target::opt_level    level{target::opt_level::O0};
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
