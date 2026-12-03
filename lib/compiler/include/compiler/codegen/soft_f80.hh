#pragma once

#include <string_view>

#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/codegen/error.hh"

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::codegen {

// Only x86 has x87 hardware; everywhere else an `f80` is 80 bits that compiler_rt computes on
[[nodiscard]] auto needs_soft_f80(const llvm::Triple& triple) -> bool;

// Off x86, LLVM can't lower `x86_fp80`, so this turns every `f80` operation into a compiler_rt call
// and stores each `f80` as an `i80`, as Zig does. Conversions between any float and an integer
// wider than 128 bits become memory-based calls (`__floateisf`, `__fixdfei`, ...) the same way.
// Run once, right after lowering. Does nothing on x86.
[[nodiscard]] auto soften_f80(llvm::Module& module) -> stdx::result<void, diagnostic>;

// The ABI alignment `type` has once `soften_f80` stores its `f80`s as `i80`s, so a lowered layout
// is the same before and after
[[nodiscard]] auto f80_storage_align(const llvm::Module& module, llvm::Type* type) -> u64;

// Whether `symbol` is one of the routines `soften_f80` calls
[[nodiscard]] auto is_soft_f80_routine(std::string_view symbol) -> bool;

} // namespace ghoti::codegen
