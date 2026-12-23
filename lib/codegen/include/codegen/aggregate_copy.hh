#pragma once

#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <llvm/IR/Argument.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Alignment.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::codegen {

// What lowering placed, which the ABI passes use instead of slots of their own
struct placement {
    // Each call GIR writes into a slot, with that slot
    ankerl::unordered_dense::map<llvm::CallInst*, llvm::Value*> calls;
    // Each function's result slot, which becomes its `sret` pointer when it gets one
    ankerl::unordered_dense::set<llvm::AllocaInst*> results;
};

// A result slot's attributes: only the callee reaches it, and every byte of a `ty` is writable
[[nodiscard]] auto sret_attributes(llvm::LLVMContext&      context,
                                   const llvm::DataLayout& layout,
                                   llvm::Type*             ty) -> llvm::AttributeSet;

// A scalar inside an aggregate: where it sits and how to reach it
struct aggregate_leaf {
    u64              offset{0};
    llvm::Type*      type{nullptr};
    std::vector<u32> path;
};

// Moves whole aggregates between values and memory as byte copies wherever it can, since
// instruction selection expands a first-class aggregate into one value per element
class aggregate_copier {
  public:
    explicit aggregate_copier(llvm::Module& module)
        : module_{module}, layout_{module.getDataLayout()} {}

    auto copy_bytes(llvm::IRBuilder<>& builder, llvm::Value* dest, llvm::Value* src, llvm::Type* ty)
        -> void;

    // The scalars `ty` is made of, when there are at most `limit` and they cover its every byte
    [[nodiscard]] auto exact_leaves(llvm::Type* ty, usize limit) const
        -> stdx::option<std::vector<aggregate_leaf>>;

    // One scalar of the aggregate `value` as it is at `at`, read without taking the whole apart
    [[nodiscard]] auto leaf_value(llvm::Value*          value,
                                  const aggregate_leaf& leaf,
                                  llvm::Instruction&    at) -> llvm::Value*;

    // Uses of a by-value parameter that now arrives as its scalars take them directly
    static auto redirect_split_param(llvm::Argument&                  old_arg,
                                     gsl::span<llvm::Argument* const> scalars,
                                     gsl::span<const aggregate_leaf>  leaves) -> void;

    // Writes `value` to `dest`, aligned to `align`, taking an aggregate apart where it can
    auto write_value(llvm::IRBuilder<>& builder,
                     llvm::Value*       dest,
                     llvm::Value*       value,
                     llvm::Align        align) -> void;

    // Erases `value` and whatever only it kept alive
    auto erase_if_dead(llvm::Value* value) -> void;

    [[nodiscard]] static auto entry_alloca(llvm::Function& fn, llvm::Type* ty) -> llvm::AllocaInst*;

    // Uses of a by-value parameter that now arrives by pointer read through that pointer
    auto redirect_indirect_param(llvm::Argument& old_arg, llvm::Argument& pointer, llvm::Type* ty)
        -> void;

    // Every `ret value` writes through `sret` and returns nothing
    auto redirect_returns(llvm::Function& fn, llvm::Value* sret, llvm::Type* ty) -> void;

    // The function's result slot, if lowering made one, becomes `sret` itself
    static auto place_result(llvm::Function& fn, llvm::Value* sret, placement& placed) -> void;

    // `call`'s placed slot, its store dropped; none if absent or short of `align` when not `typed`
    [[nodiscard]] auto
    placed_slot(llvm::CallInst& call, llvm::Align align, placement& placed, bool typed = false)
        -> llvm::Value*;

    // Copies a by-value argument into its caller-owned slot
    auto
    materialize_argument(llvm::Value* arg, llvm::Value* slot, llvm::Type* ty, llvm::CallInst& call)
        -> void;

    // Uses of a call's by-value result read the `sret` slot it now lands in
    auto redirect_sret_result(llvm::CallInst& call, llvm::Value* slot, llvm::Type* ty) -> void;

    [[nodiscard]] auto used_memcpy() const noexcept -> bool { return memcpy_used_; }

  private:
    [[nodiscard]] auto spill_constant(llvm::Constant* constant) -> llvm::GlobalVariable*;

    // Where a loaded aggregate still reads from at `at`: its source, or a copy if memory changed
    [[nodiscard]] auto stable_source(llvm::LoadInst& load, const llvm::Instruction* at)
        -> llvm::Value*;

    // Appends `ty`'s scalars at `offset`, failing past `limit` or at a byte none of them covers
    [[nodiscard]] auto collect_leaves(llvm::Type*                  ty,
                                      u64                          offset,
                                      std::vector<u32>&            path,
                                      usize                        limit,
                                      std::vector<aggregate_leaf>& out) const -> bool;

  private:
    llvm::Module&                                                        module_;
    const llvm::DataLayout&                                              layout_;
    bool                                                                 memcpy_used_{false};
    ankerl::unordered_dense::map<llvm::Constant*, llvm::GlobalVariable*> spilled_;
    ankerl::unordered_dense::map<llvm::LoadInst*, llvm::AllocaInst*>     snapshots_;
};

} // namespace ghoti::codegen
