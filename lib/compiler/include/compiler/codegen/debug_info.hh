#pragma once

#include <string>
#include <string_view>

#include <ankerl/unordered_dense.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/gir/function.hh"
#include "support/diagnostic.hh"

namespace ghoti::codegen {

// The debug info of one LLVM module: its compile unit, a file per source and a subprogram per
// function. The module's target triple is read when this is made, to pick DWARF or CodeView
class debug_info {
  public:
    debug_info(llvm::Module& mod, std::string_view root_file, bool optimized);
    ~debug_info() = default;
    MAKE_PINNED(debug_info);

    // A subprogram for `fn`, lowered from the GIR function `from`, attached to it
    auto define_function(llvm::Function& fn, const gir::function& from) -> llvm::DISubprogram&;

    // `at`, a 0-based source location, in `scope`. Line 0 when the compiler made the code itself
    [[nodiscard]] auto location(llvm::DISubprogram& scope, stdx::option<source_location> at)
        -> llvm::DILocation*;

    // Where `scope`'s function is declared
    [[nodiscard]] auto declaration(llvm::DISubprogram& scope) -> llvm::DILocation*;

    // Resolves what the subprograms left open, which the module needs before it is verified
    auto finalize() -> void;

  private:
    [[nodiscard]] auto file_of(std::string_view path) -> llvm::DIFile&;

  private:
    llvm::Module&                                            module_;
    llvm::DIBuilder                                          builder_;
    ankerl::unordered_dense::map<std::string, llvm::DIFile*> files_;
    llvm::DICompileUnit*                                     unit_{nullptr};
    // A function's type, until each function gets its own
    llvm::DISubroutineType* unknown_type_{nullptr};
    bool                    optimized_{false};
};

} // namespace ghoti::codegen
