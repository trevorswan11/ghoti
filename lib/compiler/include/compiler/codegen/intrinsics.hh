#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/types/type.hh"

namespace llvm {

class LLVMContext;
class Triple;
class Type;

} // namespace llvm

namespace ghoti::codegen {

// The LLVM type a value of `t` has when passed to or returned from an intrinsic, or `nullptr` for
// a type an intrinsic can't take
[[nodiscard]] auto
intrinsic_value_type(llvm::LLVMContext& context, const types::type& t, u32 ptr_bits) -> llvm::Type*;

// Why `@llvmIntrinsic(name, ret, args...)` can't call the intrinsic on `triple` (`none` if it can)
[[nodiscard]] auto
check_llvm_intrinsic(std::string_view                                   name,
                     const types::type&                                 return_type,
                     gsl::span<const gsl::not_null<const types::type*>> arg_types,
                     const llvm::Triple&                                triple,
                     stdx::option<std::vector<usize>&>                  immediate_args = stdx::none)
    -> stdx::option<std::string>;

} // namespace ghoti::codegen
