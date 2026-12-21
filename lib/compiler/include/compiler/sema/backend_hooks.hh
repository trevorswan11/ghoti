#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/fixed/vector.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/target/cpu.hh"
#include "compiler/target/options.hh"
#include "compiler/types/type.hh"

namespace ghoti::sema {

// What analysis can only learn from the code generator; one stateless instance serves every target
class backend_hooks {
  public:
    backend_hooks()                                        = default;
    backend_hooks(const backend_hooks&)                    = delete;
    backend_hooks(backend_hooks&&)                         = delete;
    auto operator=(const backend_hooks&) -> backend_hooks& = delete;
    auto operator=(backend_hooks&&) -> backend_hooks&      = delete;
    virtual ~backend_hooks()                               = default;

    // Why `@llvmIntrinsic` can't call `name` (`none` if it can), noting its immediate arguments
    [[nodiscard]] virtual auto
    check_llvm_intrinsic(std::string_view                                   name,
                         const types::type&                                 return_type,
                         gsl::span<const gsl::not_null<const types::type*>> arg_types,
                         stdx::option<std::string_view>                     triple,
                         std::vector<usize>& immediate_args) const -> stdx::option<std::string> = 0;

    // Whether `constraint` is exactly one well-formed asm constraint of the given direction
    [[nodiscard]] virtual auto valid_asm_constraint(std::string_view constraint,
                                                    bool             is_output) const -> bool = 0;

    // Whether the code generator lowers `conv`'s C passing rules for aggregates on `triple`
    [[nodiscard]] virtual auto has_c_abi_model(ast::calling_convention        conv,
                                               stdx::option<std::string_view> triple) const
        -> bool = 0;

    // The CPU `target_opts` generates code for and the features it enables, or why it can't be
    // resolved
    [[nodiscard]] virtual auto resolve_target_cpu(const target::target_options& target_opts) const
        -> stdx::result<target::target_cpu, std::string> = 0;

    // Every architecture family's CPU features, in a fixed order
    [[nodiscard]] virtual auto cpu_feature_families() const
        -> stdx::fixed::vector<gsl::not_null<const target::cpu_feature_family*>,
                               target::MAX_CPU_FEATURE_FAMILIES> = 0;

    // The family `triple`'s architecture belongs to, if ghoti knows one
    [[nodiscard]] virtual auto cpu_feature_family_of(stdx::option<std::string_view> triple) const
        -> stdx::option<const target::cpu_feature_family&> = 0;
};

} // namespace ghoti::sema
