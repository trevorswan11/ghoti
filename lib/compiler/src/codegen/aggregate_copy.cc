#include "compiler/codegen/aggregate_copy.hh"

#include <algorithm>
#include <vector>

#include <gsl/span>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/DebugProgramInstruction.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>
#include <llvm/Transforms/Utils/Local.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::codegen {

namespace {

// Nothing between `from` and `to` in one block can have written memory
[[nodiscard]] auto memory_unchanged_between(const llvm::Instruction* from,
                                            const llvm::Instruction* to) -> bool {
    if (from->getParent() != to->getParent()) { return false; }
    for (const auto* inst{from->getNextNode()}; inst && inst != to; inst = inst->getNextNode()) {
        if (inst->mayWriteToMemory()) { return false; }
    }
    return true;
}

// A parameter's debug record follows it into the memory `store` writes it to, ahead of `store`
auto declare_at(llvm::Argument& param, llvm::StoreInst& store) -> void {
    llvm::SmallVector<llvm::DbgVariableRecord*> records;
    llvm::findDbgValues(&param, records);
    for (auto* record : records) {
        auto* declare{llvm::DbgVariableRecord::createDVRDeclare(store.getPointerOperand(),
                                                                record->getVariable(),
                                                                record->getExpression(),
                                                                record->getDebugLoc().get())};
        store.getParent()->insertDbgRecordBefore(declare, store.getIterator());
        record->eraseFromParent();
    }
}

} // namespace

auto aggregate_copier::copy_bytes(llvm::IRBuilder<>& builder,
                                  llvm::Value*       dest,
                                  llvm::Value*       src,
                                  llvm::Type*        ty) -> void {
    // A few words move as integers, which fast instruction selection takes and needs no `memcpy`
    constexpr u64   WORD_COPY_LIMIT{64};
    constexpr usize LEAF_COPY_LIMIT{8};
    const u64       size{layout_.getTypeAllocSize(ty).getFixedValue()};
    // Scalars that make up the whole value move as themselves, so a pointer stays a pointer
    if (const auto leaves{exact_leaves(ty, LEAF_COPY_LIMIT)}) {
        for (const auto& leaf : *leaves) {
            auto* from{builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), src, leaf.offset)};
            auto* to{builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), dest, leaf.offset)};
            builder.CreateAlignedStore(
                builder.CreateAlignedLoad(leaf.type, from, llvm::Align{1}), to, llvm::Align{1});
        }
        return;
    }
    if (size <= WORD_COPY_LIMIT) {
        for (u64 at{0}; at < size;) {
            u64 width{8};
            while (width > size - at) { width /= 2; }
            auto* word{builder.getIntNTy(static_cast<u32>(width * 8))};
            auto* from{builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), src, at)};
            auto* to{builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), dest, at)};
            builder.CreateAlignedStore(
                builder.CreateAlignedLoad(word, from, llvm::Align{1}), to, llvm::Align{1});
            at += width;
        }
        return;
    }
    builder.CreateMemCpy(dest, llvm::MaybeAlign(), src, llvm::MaybeAlign(), size);
    memcpy_used_ = true;
}

auto aggregate_copier::collect_leaves(llvm::Type*                  ty,
                                      u64                          offset,
                                      std::vector<u32>&            path,
                                      usize                        limit,
                                      std::vector<aggregate_leaf>& out) const -> bool {
    if (auto* record{llvm::dyn_cast<llvm::StructType>(ty)}) {
        const auto& placed{*layout_.getStructLayout(record)};
        for (u32 i{0}; i < record->getNumElements(); ++i) {
            path.emplace_back(i);
            const bool fits{collect_leaves(record->getElementType(i),
                                           offset + placed.getElementOffset(i).getFixedValue(),
                                           path,
                                           limit,
                                           out)};
            path.pop_back();
            if (!fits) { return false; }
        }
        return true;
    }
    if (auto* array{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
        if (array->getNumElements() > limit) { return false; }
        const u64 stride{layout_.getTypeAllocSize(array->getElementType()).getFixedValue()};
        for (u32 i{0}; i < array->getNumElements(); ++i) {
            path.emplace_back(i);
            const bool fits{
                collect_leaves(array->getElementType(), offset + i * stride, path, limit, out)};
            path.pop_back();
            if (!fits) { return false; }
        }
        return true;
    }
    // A scalar must follow the one before it with no gap, and fill the bytes it is stored in
    const u64 expected{out.empty() ? 0
                                   : out.back().offset +
                                         layout_.getTypeStoreSize(out.back().type).getFixedValue()};
    const bool whole{layout_.getTypeStoreSize(ty).getFixedValue() ==
                     layout_.getTypeAllocSize(ty).getFixedValue()};
    if (!ty->isSized() || ty->isScalableTy() || !whole || offset != expected ||
        out.size() == limit) {
        return false;
    }
    out.emplace_back<aggregate_leaf>({.offset = offset, .type = ty, .path = path});
    return true;
}

auto aggregate_copier::exact_leaves(llvm::Type* ty, usize limit) const
    -> stdx::option<std::vector<aggregate_leaf>> {
    std::vector<aggregate_leaf> leaves;
    std::vector<u32>            path;
    if (!collect_leaves(ty, 0, path, limit, leaves) || leaves.empty()) { return stdx::none; }
    const auto& last{leaves.back()};
    if (last.offset + layout_.getTypeStoreSize(last.type).getFixedValue() !=
        layout_.getTypeAllocSize(ty).getFixedValue()) {
        return stdx::none;
    }
    return leaves;
}

auto aggregate_copier::leaf_value(llvm::Value*          value,
                                  const aggregate_leaf& leaf,
                                  llvm::Instruction&    at) -> llvm::Value* {
    // A constant's field and a field an `insertvalue` set are there to take
    if (auto* found{llvm::FindInsertedValue(value, leaf.path)}) { return found; }
    llvm::IRBuilder<> builder{&at};
    if (auto* load{llvm::dyn_cast<llvm::LoadInst>(value)}; load && !load->isVolatile()) {
        auto* from{builder.CreateConstInBoundsGEP1_64(
            builder.getInt8Ty(), stable_source(*load, &at), leaf.offset)};
        return builder.CreateAlignedLoad(leaf.type, from, llvm::Align{1});
    }
    return builder.CreateExtractValue(value, leaf.path);
}

auto aggregate_copier::redirect_split_param(llvm::Argument&                  old_arg,
                                            gsl::span<llvm::Argument* const> scalars,
                                            gsl::span<const aggregate_leaf>  leaves) -> void {
    for (auto* user : llvm::make_early_inc_range(old_arg.users())) {
        if (auto* store{llvm::dyn_cast<llvm::StoreInst>(user)};
            store && !store->isVolatile() && store->getValueOperand() == &old_arg) {
            declare_at(old_arg, *store);
            llvm::IRBuilder<> builder{store};
            for (usize i{0}; i < leaves.size(); ++i) {
                auto* to{builder.CreateConstInBoundsGEP1_64(
                    builder.getInt8Ty(), store->getPointerOperand(), leaves[i].offset)};
                builder.CreateAlignedStore(
                    scalars[i], to, llvm::commonAlignment(store->getAlign(), leaves[i].offset));
            }
            store->eraseFromParent();
            continue;
        }
        if (auto* extract{llvm::dyn_cast<llvm::ExtractValueInst>(user)}) {
            const auto wanted{std::ranges::find_if(leaves, [&](const aggregate_leaf& leaf) {
                return std::ranges::equal(leaf.path, extract->indices());
            })};
            if (wanted != leaves.end()) {
                extract->replaceAllUsesWith(scalars[static_cast<usize>(wanted - leaves.begin())]);
                extract->eraseFromParent();
            }
        }
    }
    if (old_arg.use_empty()) { return; }

    // Anything else gets the whole value, rebuilt once in the function the body now sits in
    auto&             entry{scalars.front()->getParent()->getEntryBlock()};
    llvm::IRBuilder<> builder{&*entry.getFirstInsertionPt()};
    llvm::Value*      whole{llvm::PoisonValue::get(old_arg.getType())};
    for (usize i{0}; i < leaves.size(); ++i) {
        whole = builder.CreateInsertValue(whole, scalars[i], leaves[i].path);
    }
    old_arg.replaceAllUsesWith(whole);
}

auto aggregate_copier::spill_constant(llvm::Constant* constant) -> llvm::GlobalVariable* {
    if (const auto known{spilled_.find(constant)}; known != spilled_.end()) {
        return known->second;
    }
    auto* global{new llvm::GlobalVariable{module_,
                                          constant->getType(),
                                          true,
                                          llvm::GlobalValue::PrivateLinkage,
                                          constant,
                                          ".agg.init"}};
    global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    spilled_.emplace(constant, global);
    return global;
}

auto aggregate_copier::stable_source(llvm::LoadInst& load, const llvm::Instruction* at)
    -> llvm::Value* {
    if (memory_unchanged_between(&load, at)) { return load.getPointerOperand(); }
    auto& snapshot{snapshots_[&load]};
    if (!snapshot) {
        snapshot = entry_alloca(*load.getFunction(), load.getType());
        llvm::IRBuilder<> builder{load.getNextNode()};
        copy_bytes(builder, snapshot, load.getPointerOperand(), load.getType());
    }
    return snapshot;
}

auto aggregate_copier::write_value(llvm::IRBuilder<>& builder,
                                   llvm::Value*       dest,
                                   llvm::Value*       value,
                                   llvm::Align        align) -> void {
    auto* ty{value->getType()};
    if (llvm::isa<llvm::UndefValue>(value)) { return; }
    if (!ty->isAggregateType()) {
        builder.CreateAlignedStore(value, dest, align);
        return;
    }
    if (auto* constant{llvm::dyn_cast<llvm::Constant>(value)}) {
        // A few scalars are stored as the immediates they are, with nothing to copy from
        constexpr usize IMMEDIATE_LIMIT{8};
        if (const auto leaves{exact_leaves(ty, IMMEDIATE_LIMIT)}) {
            for (const auto& leaf : *leaves) {
                auto* scalar{llvm::FindInsertedValue(constant, leaf.path)};
                if (!scalar || llvm::isa<llvm::UndefValue>(scalar)) { continue; }
                auto* to{
                    builder.CreateConstInBoundsGEP1_64(builder.getInt8Ty(), dest, leaf.offset)};
                builder.CreateAlignedStore(scalar, to, llvm::commonAlignment(align, leaf.offset));
            }
            return;
        }
        // Zero is set, with no copy of it kept to read from
        if (constant->isNullValue()) {
            builder.CreateMemSet(
                dest, builder.getInt8(0), layout_.getTypeAllocSize(ty).getFixedValue(), align);
            return;
        }
        copy_bytes(builder, dest, spill_constant(constant), ty);
        return;
    }
    if (auto* load{llvm::dyn_cast<llvm::LoadInst>(value)}; load && !load->isVolatile()) {
        copy_bytes(builder, dest, stable_source(*load, &*builder.GetInsertPoint()), ty);
        return;
    }
    if (auto* insert{llvm::dyn_cast<llvm::InsertValueInst>(value)}) {
        write_value(builder, dest, insert->getAggregateOperand(), align);
        std::vector<llvm::Value*> path{builder.getInt32(0)};
        for (const auto index : insert->indices()) { path.emplace_back(builder.getInt32(index)); }
        const auto offset{layout_.getIndexedOffsetInType(ty, path)};
        write_value(builder,
                    builder.CreateInBoundsGEP(ty, dest, path),
                    insert->getInsertedValueOperand(),
                    llvm::commonAlignment(align, static_cast<u64>(offset)));
        return;
    }
    builder.CreateAlignedStore(value, dest, align);
}

auto aggregate_copier::erase_if_dead(llvm::Value* value) -> void {
    if (auto* inst{llvm::dyn_cast_or_null<llvm::Instruction>(value)};
        inst && llvm::isInstructionTriviallyDead(inst)) {
        // A snapshot is found by its load's address, which a later instruction may be given
        llvm::RecursivelyDeleteTriviallyDeadInstructions(
            inst, nullptr, nullptr, [this](llvm::Value* gone) {
                if (auto* load{llvm::dyn_cast<llvm::LoadInst>(gone)}) { snapshots_.erase(load); }
            });
    }
}

auto sret_attributes(llvm::LLVMContext& context, const llvm::DataLayout& layout, llvm::Type* ty)
    -> llvm::AttributeSet {
    llvm::AttrBuilder attrs{context};
    attrs.addStructRetAttr(ty);
    attrs.addAttribute(llvm::Attribute::NoAlias);
    attrs.addAttribute(llvm::Attribute::Writable);
    attrs.addAttribute(llvm::Attribute::DeadOnUnwind);
    attrs.addAlignmentAttr(layout.getABITypeAlign(ty));
    attrs.addDereferenceableAttr(layout.getTypeAllocSize(ty).getFixedValue());
    return llvm::AttributeSet::get(context, attrs);
}

auto aggregate_copier::entry_alloca(llvm::Function& fn, llvm::Type* ty) -> llvm::AllocaInst* {
    llvm::IRBuilder<> builder{&*fn.getEntryBlock().getFirstInsertionPt()};
    return builder.CreateAlloca(ty, nullptr, "agg.tmp");
}

auto aggregate_copier::redirect_indirect_param(llvm::Argument& old_arg,
                                               llvm::Argument& pointer,
                                               llvm::Type*     ty) -> void {
    const auto stores{std::ranges::count_if(old_arg.users(), [&](const llvm::User* user) {
        const auto* store{llvm::dyn_cast<llvm::StoreInst>(user)};
        return store && store->getValueOperand() == &old_arg;
    })};
    if (stores == 1) {
        auto*      store{[&] -> llvm::StoreInst* {
            for (auto* user : old_arg.users()) {
                auto* candidate{llvm::dyn_cast<llvm::StoreInst>(user)};
                if (candidate && candidate->getValueOperand() == &old_arg) { return candidate; }
            }
            return nullptr;
        }()};
        auto*      slot{llvm::dyn_cast<llvm::AllocaInst>(store->getPointerOperand())};
        auto&      entry{pointer.getParent()->getEntryBlock()};
        const bool reusable{!store->isVolatile() && slot && slot->isStaticAlloca() &&
                            slot->getParent() == &entry && store->getParent() == &entry &&
                            slot->getAllocatedType() == ty &&
                            slot->getAlign() <= layout_.getABITypeAlign(ty)};
        if (reusable) {
            declare_at(old_arg, *store);
            store->eraseFromParent();
            slot->replaceAllUsesWith(&pointer);
            slot->eraseFromParent();
        }
    }

    for (auto* user : llvm::make_early_inc_range(old_arg.users())) {
        auto* store{llvm::dyn_cast<llvm::StoreInst>(user)};
        if (!store || store->isVolatile() || store->getValueOperand() != &old_arg) { continue; }
        declare_at(old_arg, *store);
        llvm::IRBuilder<> builder{store};
        copy_bytes(builder, store->getPointerOperand(), &pointer, ty);
        store->eraseFromParent();
    }
    if (old_arg.use_empty()) { return; }
    llvm::IRBuilder<> builder{&*pointer.getParent()->getEntryBlock().getFirstInsertionPt()};
    old_arg.replaceAllUsesWith(builder.CreateLoad(ty, &pointer, "agg.param"));
}

auto aggregate_copier::place_result(llvm::Function& fn, llvm::Value* sret, placement& placed)
    -> void {
    for (auto& inst : llvm::make_early_inc_range(fn.getEntryBlock())) {
        auto* slot{llvm::dyn_cast<llvm::AllocaInst>(&inst)};
        if (!slot || !placed.results.contains(slot)) { continue; }
        placed.results.erase(slot);
        // A call placed in the result slot now writes through `sret`
        for (auto& [call, into] : placed.calls) {
            if (into == slot) { into = sret; }
        }
        slot->replaceAllUsesWith(sret);
        slot->eraseFromParent();
        return;
    }
}

auto aggregate_copier::placed_slot(llvm::CallInst& call,
                                   llvm::Align     align,
                                   placement&      placed,
                                   bool            typed) -> llvm::Value* {
    const auto found{placed.calls.find(&call)};
    if (found == placed.calls.end()) { return nullptr; }
    auto* slot{found->second};
    placed.calls.erase(found);

    // Lowering stores the result into the slot and nothing else reads it
    auto* store{call.hasOneUse() ? llvm::dyn_cast<llvm::StoreInst>(*call.user_begin()) : nullptr};
    if (!store || store->isVolatile() || store->getPointerOperand() != slot) { return nullptr; }

    // GIR places a result only where its type goes, so a `typed` slot is aligned enough
    if (!typed && slot->getPointerAlignment(layout_) < align) {
        auto* alloca{llvm::dyn_cast<llvm::AllocaInst>(slot->stripPointerCasts())};
        if (!alloca) { return nullptr; }
        alloca->setAlignment(std::max(alloca->getAlign(), align));
    }
    store->eraseFromParent();
    return slot;
}

auto aggregate_copier::redirect_returns(llvm::Function& fn, llvm::Value* sret, llvm::Type* ty)
    -> void {
    for (auto& block : fn) {
        auto* ret{llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())};
        if (!ret || !ret->getReturnValue()) { continue; }
        auto*             value{ret->getReturnValue()};
        llvm::IRBuilder<> builder{ret};
        // What the result slot holds is already where `sret` points
        if (auto* load{llvm::dyn_cast<llvm::LoadInst>(value)};
            load && !load->isVolatile() && load->getPointerOperand() == sret) {
            builder.CreateRetVoid();
            ret->eraseFromParent();
            erase_if_dead(value);
            continue;
        }
        write_value(builder, sret, value, layout_.getABITypeAlign(ty));
        builder.CreateRetVoid();
        ret->eraseFromParent();
        erase_if_dead(value);
    }
}

auto aggregate_copier::materialize_argument(llvm::Value*    arg,
                                            llvm::Value*    slot,
                                            llvm::Type*     ty,
                                            llvm::CallInst& call) -> void {
    // Snapshot a loaded argument where it was read, so later argument evaluation cannot race it
    if (auto* load{llvm::dyn_cast<llvm::LoadInst>(arg)}; load && !load->isVolatile()) {
        llvm::IRBuilder<> builder{load->getNextNode()};
        copy_bytes(builder, slot, load->getPointerOperand(), ty);
        return;
    }
    llvm::IRBuilder<> builder{&call};
    write_value(builder, slot, arg, layout_.getABITypeAlign(ty));
}

auto aggregate_copier::redirect_sret_result(llvm::CallInst& call, llvm::Value* slot, llvm::Type* ty)
    -> void {
    for (auto* user : llvm::make_early_inc_range(call.users())) {
        auto* store{llvm::dyn_cast<llvm::StoreInst>(user)};
        if (!store || store->isVolatile() || store->getValueOperand() != &call) { continue; }
        llvm::IRBuilder<> builder{store};
        copy_bytes(builder, store->getPointerOperand(), slot, ty);
        store->eraseFromParent();
    }
    if (call.use_empty()) { return; }
    llvm::IRBuilder<> builder{call.getNextNode()};
    call.replaceAllUsesWith(builder.CreateLoad(ty, slot, "agg.result"));
}

} // namespace ghoti::codegen
