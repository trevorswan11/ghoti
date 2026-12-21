#pragma once

#include "compiler/sema/backend_hooks.hh"

namespace ghoti::codegen {

// LLVM's answers to the questions analysis asks the code generator
[[nodiscard]] auto llvm_backend_hooks() noexcept -> const sema::backend_hooks&;

} // namespace ghoti::codegen
