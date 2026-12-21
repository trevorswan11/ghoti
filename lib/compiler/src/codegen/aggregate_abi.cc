#include "compiler/codegen/aggregate_abi.hh"

#include <algorithm>
#include <utility>
#include <vector>

#include <llvm/IR/Argument.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/CallingConv.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/codegen/aggregate_copy.hh"

namespace ghoti::codegen {

namespace {

// Past this, a by-value aggregate costs more than a pointer to it
constexpr u64 max_direct_aggregate_bytes{256};

class aggregate_lowering {
  public:
    aggregate_lowering(llvm::Module& module, placement& placed)
        : module_{module}, layout_{module.getDataLayout()}, context_{module.getContext()},
          copier_{module}, placed_{placed} {}

    auto run() -> bool {
        drop_empty_copies();
        rewrite_signatures();
        rewrite_calls();
        rewrite_copies();
        return copier_.used_memcpy();
    }

  private:
    // How one by-value parameter arrives: as it was, behind a pointer, or as its scalars
    struct param_shape {
        llvm::Type*                 indirect{nullptr};
        std::vector<aggregate_leaf> scalars;

        [[nodiscard]] auto slots() const noexcept -> u32 {
            return scalars.empty() ? 1U : static_cast<u32>(scalars.size());
        }
    };

    // How a signature changes: its aggregate parameters and its aggregate result
    struct abi_shape {
        llvm::FunctionType*      lowered{nullptr};
        llvm::Type*              sret_type{nullptr};
        std::vector<param_shape> params;
    };

  private:
    // `attrs` moved to the rewritten signature: a direct parameter keeps its own
    [[nodiscard]] auto rewritten_attributes(llvm::AttributeList attrs, const abi_shape& shape) const
        -> llvm::AttributeList {
        std::vector<llvm::AttributeSet> params;
        if (shape.sret_type) {
            params.emplace_back(sret_attributes(context_, layout_, shape.sret_type));
        }
        for (u32 idx{0}; idx < shape.params.size(); ++idx) {
            const auto& param{shape.params[idx]};
            if (auto* aggregate{param.indirect}) {
                llvm::AttrBuilder copy{context_};
                copy.addAttribute(llvm::Attribute::NoAlias);
                copy.addAttribute(llvm::Attribute::NonNull);
                copy.addAlignmentAttr(layout_.getABITypeAlign(aggregate));
                copy.addDereferenceableAttr(layout_.getTypeAllocSize(aggregate).getFixedValue());
                params.emplace_back(llvm::AttributeSet::get(context_, copy));
            } else if (!param.scalars.empty()) {
                // What described the whole value says nothing of one scalar in it
                params.resize(params.size() + param.scalars.size());
            } else {
                params.emplace_back(attrs.getParamAttrs(idx));
            }
        }
        const auto ret{shape.sret_type ? llvm::AttributeSet{} : attrs.getRetAttrs()};
        return llvm::AttributeList::get(context_, attrs.getFnAttrs(), ret, params);
    }

    [[nodiscard]] auto is_large(llvm::Type* ty) const -> bool {
        return ty->isAggregateType() && ty->isSized() &&
               (layout_.getTypeAllocSize(ty).getFixedValue() > max_direct_aggregate_bytes ||
                part_count(ty, max_direct_aggregate_bytes + 1) > max_direct_aggregate_bytes);
    }

    // Counts parts LLVM visits splitting by-value `ty` (ZSTs add for free), capped at `limit`
    [[nodiscard]] static auto part_count(llvm::Type* ty, u64 limit) -> u64 {
        if (auto* array{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
            const u64 n{array->getNumElements()};
            const u64 each{part_count(array->getElementType(), limit)};
            return n > limit / each ? limit : std::max<u64>(1, n * each);
        }
        if (auto* record{llvm::dyn_cast<llvm::StructType>(ty)}) {
            u64 total{0};
            for (auto* field : record->elements()) {
                total = std::min(limit, total + part_count(field, limit));
                if (total == limit) { break; }
            }
            return std::max<u64>(1, total);
        }
        return 1;
    }

    // Whether `ty` holds bytes to pass around at all
    [[nodiscard]] auto is_held(llvm::Type* ty) const -> bool {
        return ty->isAggregateType() && ty->isSized() &&
               layout_.getTypeAllocSize(ty).getFixedValue() > 0;
    }

    // Whether `ty` goes through memory under `conv`, as every aggregate does under ghoti's own
    [[nodiscard]] auto is_indirect(llvm::Type* ty, llvm::CallingConv::ID conv) const -> bool {
        return (conv == llvm::CallingConv::Fast && is_held(ty)) || is_large(ty);
    }

    [[nodiscard]] auto shape_of(llvm::FunctionType* fn_ty, llvm::CallingConv::ID conv) const
        -> stdx::option<abi_shape> {
        // A value of this many scalars takes as many registers as a pointer to it and a length
        constexpr usize max_split_scalars{2};

        abi_shape                shape;
        std::vector<llvm::Type*> params;
        auto*                    ret_ty{fn_ty->getReturnType()};
        auto*                    ptr_ty{llvm::PointerType::get(context_, 0)};
        if (is_indirect(ret_ty, conv)) {
            shape.sret_type = ret_ty;
            ret_ty          = llvm::Type::getVoidTy(context_);
            params.emplace_back(ptr_ty);
        }
        bool any_changed{false};
        for (auto* param : fn_ty->params()) {
            auto& placed{shape.params.emplace_back()};
            if (!is_indirect(param, conv)) {
                params.emplace_back(param);
                continue;
            }
            any_changed = true;
            auto scalars{conv == llvm::CallingConv::Fast
                             ? copier_.exact_leaves(param, max_split_scalars)
                             : stdx::none};
            if (!scalars) {
                placed.indirect = param;
                params.emplace_back(ptr_ty);
                continue;
            }
            for (const auto& scalar : *scalars) { params.emplace_back(scalar.type); }
            placed.scalars = std::move(*scalars);
        }
        if (!shape.sret_type && !any_changed) { return stdx::none; }
        shape.lowered = llvm::FunctionType::get(ret_ty, params, fn_ty->isVarArg());
        return shape;
    }

    auto rewrite_signatures() -> void {
        PROFILE_FUNCTION();
        std::vector<llvm::Function*> candidates;
        for (auto& fn : module_) {
            if (!fn.isIntrinsic() && shape_of(fn.getFunctionType(), fn.getCallingConv())) {
                candidates.emplace_back(&fn);
            }
        }

        for (auto* old_fn : candidates) {
            const auto shape{*shape_of(old_fn->getFunctionType(), old_fn->getCallingConv())};
            auto*      new_fn{llvm::Function::Create(
                shape.lowered, old_fn->getLinkage(), old_fn->getAddressSpace(), "", &module_)};
            new_fn->copyAttributesFrom(old_fn);
            new_fn->setComdat(old_fn->getComdat());
            new_fn->setAttributes(rewritten_attributes(old_fn->getAttributes(), shape));
            new_fn->takeName(old_fn);
            // The body's locations name the old function's subprogram, which is now this one's
            new_fn->setSubprogram(old_fn->getSubprogram());

            if (!old_fn->isDeclaration()) {
                new_fn->splice(new_fn->end(), old_fn);
                u32 slot{shape.sret_type ? 1U : 0U};
                for (auto& old_arg : old_fn->args()) {
                    const auto& param{shape.params[old_arg.getArgNo()]};
                    auto&       new_arg{*new_fn->getArg(slot)};
                    if (!param.scalars.empty()) {
                        std::vector<llvm::Argument*> scalars;
                        for (u32 i{0}; i < param.slots(); ++i) {
                            scalars.emplace_back(new_fn->getArg(slot + i));
                        }
                        copier_.redirect_split_param(old_arg, scalars, param.scalars);
                    } else if (param.indirect) {
                        new_arg.takeName(&old_arg);
                        copier_.redirect_indirect_param(old_arg, new_arg, param.indirect);
                    } else {
                        new_arg.takeName(&old_arg);
                        old_arg.replaceAllUsesWith(&new_arg);
                    }
                    slot += param.slots();
                }
                if (shape.sret_type) {
                    copier_.place_result(*new_fn, new_fn->getArg(0), placed_);
                    copier_.redirect_returns(*new_fn, new_fn->getArg(0), shape.sret_type);
                }
            }

            old_fn->replaceAllUsesWith(new_fn);
            old_fn->eraseFromParent();
        }
    }

    auto rewrite_calls() -> void {
        PROFILE_FUNCTION();
        std::vector<llvm::CallInst*> calls;
        for (auto& fn : module_) {
            for (auto& inst : llvm::instructions(fn)) {
                auto* call{llvm::dyn_cast<llvm::CallInst>(&inst)};
                if (!call) { continue; }
                if (const auto* callee{call->getCalledFunction()};
                    callee && callee->isIntrinsic()) {
                    continue;
                }
                if (shape_of(call->getFunctionType(), call->getCallingConv())) {
                    calls.emplace_back(call);
                }
            }
        }

        for (auto* call : calls) {
            const auto shape{*shape_of(call->getFunctionType(), call->getCallingConv())};
            auto&      caller{*call->getFunction()};

            std::vector<llvm::Value*> args;
            llvm::Value*              sret_slot{nullptr};
            if (shape.sret_type) {
                // A slot GIR placed the result in takes it directly
                sret_slot = copier_.placed_slot(
                    *call, layout_.getABITypeAlign(shape.sret_type), placed_, true);
                if (!sret_slot) {
                    sret_slot = aggregate_copier::entry_alloca(caller, shape.sret_type);
                }
                args.emplace_back(sret_slot);
            }
            std::vector<llvm::Value*> copied_from;
            for (u32 idx{0}; idx < call->arg_size(); ++idx) {
                auto*             arg{call->getArgOperand(idx)};
                const param_shape direct;
                const auto&       param{idx < shape.params.size() ? shape.params[idx] : direct};
                if (!param.scalars.empty()) {
                    for (const auto& scalar : param.scalars) {
                        args.emplace_back(copier_.leaf_value(arg, scalar, *call));
                    }
                    copied_from.emplace_back(arg);
                    continue;
                }
                if (!param.indirect) {
                    args.emplace_back(arg);
                    continue;
                }
                auto* slot{aggregate_copier::entry_alloca(caller, param.indirect)};
                copier_.materialize_argument(arg, slot, param.indirect, *call);
                args.emplace_back(slot);
                copied_from.emplace_back(arg);
            }

            llvm::IRBuilder<> builder{call};
            auto* lowered{builder.CreateCall(shape.lowered, call->getCalledOperand(), args)};
            lowered->setCallingConv(call->getCallingConv());
            lowered->setAttributes(rewritten_attributes(call->getAttributes(), shape));
            if (shape.sret_type) {
                copier_.redirect_sret_result(*call, sret_slot, shape.sret_type);
            } else if (!call->getType()->isVoidTy()) {
                lowered->takeName(call);
                call->replaceAllUsesWith(lowered);
            }
            placed_.calls.erase(call);
            call->eraseFromParent();
            std::ranges::sort(copied_from);
            copied_from.erase(std::ranges::unique(copied_from).begin(), copied_from.end());
            for (auto* arg : copied_from) { copier_.erase_if_dead(arg); }
        }
    }

    // A value holding no bytes moves nothing, and the backend would split a load or store of one
    // into each of its elements, however many
    auto drop_empty_copies() -> void {
        PROFILE_FUNCTION();
        const auto                      is_empty{[&](llvm::Type* ty) {
            return ty->isAggregateType() && ty->isSized() &&
                   layout_.getTypeAllocSize(ty).getFixedValue() == 0;
        }};
        std::vector<llvm::Instruction*> dead;
        for (auto& fn : module_) {
            for (auto& inst : llvm::instructions(fn)) {
                if (auto* store{llvm::dyn_cast<llvm::StoreInst>(&inst)};
                    store && is_empty(store->getValueOperand()->getType())) {
                    dead.emplace_back(store);
                } else if (auto* load{llvm::dyn_cast<llvm::LoadInst>(&inst)};
                           load && is_empty(load->getType())) {
                    load->replaceAllUsesWith(llvm::UndefValue::get(load->getType()));
                    dead.emplace_back(load);
                }
            }
        }
        for (auto* inst : dead) { inst->eraseFromParent(); }
    }

    // Any remaining whole-aggregate store is taken apart or becomes a byte copy
    auto rewrite_copies() -> void {
        PROFILE_FUNCTION();
        std::vector<llvm::StoreInst*> stores;
        for (auto& fn : module_) {
            for (auto& inst : llvm::instructions(fn)) {
                auto* store{llvm::dyn_cast<llvm::StoreInst>(&inst)};
                if (store && !store->isVolatile() && is_held(store->getValueOperand()->getType())) {
                    stores.emplace_back(store);
                }
            }
        }
        for (auto* store : stores) {
            auto*             value{store->getValueOperand()};
            llvm::IRBuilder<> builder{store};
            copier_.write_value(builder, store->getPointerOperand(), value, store->getAlign());
            store->eraseFromParent();
            copier_.erase_if_dead(value);
        }
    }

  private:
    llvm::Module&           module_;
    const llvm::DataLayout& layout_;
    llvm::LLVMContext&      context_;
    aggregate_copier        copier_;
    placement&              placed_;
};

} // namespace

auto lower_large_aggregates(llvm::Module& module, placement& placed) -> bool {
    PROFILE_FUNCTION();
    return aggregate_lowering{module, placed}.run();
}

} // namespace ghoti::codegen
