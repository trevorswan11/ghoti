#include "compiler/codegen/backend_hooks.hh"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <llvm/IR/InlineAsm.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/codegen/c_abi.hh"
#include "compiler/codegen/intrinsics.hh"
#include "compiler/codegen/target.hh"
#include "compiler/sema/backend_hooks.hh"
#include "compiler/target/cpu.hh"
#include "compiler/target/options.hh"
#include "compiler/target/triple.hh"
#include "compiler/types/type.hh"

namespace ghoti::codegen {

namespace {

class llvm_hooks final : public sema::backend_hooks {
  public:
    [[nodiscard]] auto
    check_llvm_intrinsic(std::string_view                                   name,
                         const types::type&                                 return_type,
                         gsl::span<const gsl::not_null<const types::type*>> arg_types,
                         stdx::option<std::string_view>                     triple,
                         std::vector<usize>&                                immediate_args) const
        -> stdx::option<std::string> override {
        return codegen::check_llvm_intrinsic(
            name, return_type, arg_types, target::resolve_target_triple(triple), immediate_args);
    }

    [[nodiscard]] auto valid_asm_constraint(std::string_view constraint, bool is_output) const
        -> bool override {
        const auto parsed{llvm::InlineAsm::ParseConstraints(constraint)};
        return parsed.size() == 1 &&
               (parsed.front().Type == llvm::InlineAsm::isOutput) == is_output &&
               parsed.front().Type != llvm::InlineAsm::isClobber;
    }

    [[nodiscard]] auto has_c_abi_model(ast::calling_convention        conv,
                                       stdx::option<std::string_view> triple) const
        -> bool override {
        const auto resolved{target::resolve_target_triple(triple)};
        return codegen::has_c_abi_model(resolved, to_llvm_callconv(conv, resolved));
    }

    [[nodiscard]] auto resolve_target_cpu(const target::target_options& target_opts) const
        -> stdx::result<target::target_cpu, std::string> override {
        auto resolved{codegen::resolve_target_cpu(target_opts)};
        if (!resolved) {
            return stdx::err{
                resolved.error().get_message().value_or("the target CPU can't be resolved")};
        }
        return std::move(*resolved);
    }

    [[nodiscard]] auto cpu_feature_families() const
        -> stdx::fixed::vector<gsl::not_null<const target::cpu_feature_family*>,
                               target::MAX_CPU_FEATURE_FAMILIES> override {
        return codegen::cpu_feature_families();
    }

    [[nodiscard]] auto cpu_feature_family_of(stdx::option<std::string_view> triple) const
        -> stdx::option<const target::cpu_feature_family&> override {
        return codegen::cpu_feature_family_of(target::resolve_target_triple(triple));
    }
};

} // namespace

auto llvm_backend_hooks() noexcept -> const sema::backend_hooks& {
    static const llvm_hooks hooks;
    return hooks;
}

} // namespace ghoti::codegen
