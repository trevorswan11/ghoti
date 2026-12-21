#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/sema/type.hh"

namespace ghoti::sema {

// The questions analysis can only answer by asking the code generator. Each takes the target
// triple, so one stateless instance serves every compilation
class backend_hooks {
  public:
    backend_hooks()                                        = default;
    backend_hooks(const backend_hooks&)                    = delete;
    backend_hooks(backend_hooks&&)                         = delete;
    auto operator=(const backend_hooks&) -> backend_hooks& = delete;
    auto operator=(backend_hooks&&) -> backend_hooks&      = delete;
    virtual ~backend_hooks()                               = default;

    // Why `@llvmIntrinsic(name, ret, args...)` can't call the intrinsic (`none` if it can),
    // recording the arguments the intrinsic takes as immediates
    [[nodiscard]] virtual auto
    check_llvm_intrinsic(std::string_view                            name,
                         const type&                                 return_type,
                         gsl::span<const gsl::not_null<const type*>> arg_types,
                         stdx::option<std::string_view>              triple,
                         std::vector<usize>& immediate_args) const -> stdx::option<std::string> = 0;

    // Whether `constraint` is exactly one well-formed asm constraint of the given direction
    [[nodiscard]] virtual auto valid_asm_constraint(std::string_view constraint,
                                                    bool             is_output) const -> bool = 0;

    // Whether the code generator lowers `conv`'s C passing rules for aggregates on `triple`
    [[nodiscard]] virtual auto has_c_abi_model(ast::calling_convention        conv,
                                               stdx::option<std::string_view> triple) const
        -> bool = 0;
};

} // namespace ghoti::sema
