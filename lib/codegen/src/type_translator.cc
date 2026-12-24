#include "codegen/type_translator.hh"
#include "target/layout.hh"

#include <algorithm>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Type.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/MathExtras.h>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/c_abi.hh"
#include "codegen/soft_f80.hh"
#include "codegen/target.hh"
#include "gir/layout.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::codegen {

auto type_translator::translate(const types::type& type) -> llvm::Type* {
    PROFILE_FUNCTION();
    switch (type.get_kind()) {
    case types::type_kind::INT: {
        // `u0` holds only 0 and takes no space, which LLVM spells as an empty struct
        const auto width{types::int_width(type)};
        if (width == 0) { return llvm::StructType::get(context_); }
        return llvm::IntegerType::get(context_, width);
    }
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE: return get_usize_ty();
    case types::type_kind::BOOL:  return get_int1_ty();
    case types::type_kind::F16:   return llvm::Type::getHalfTy(context_);
    case types::type_kind::F32:   return get_float_ty();
    case types::type_kind::F64:   return get_double_ty();
    case types::type_kind::F80:   return llvm::Type::getX86_FP80Ty(context_);
    case types::type_kind::F128:  return llvm::Type::getFP128Ty(context_);
    case types::type_kind::COMPTIME_INT:
        if (type.get_key().get_int_bits() == types::CHAR_CONSTANT_BITS) {
            return llvm::IntegerType::get(context_, types::CHAR_CONSTANT_BITS);
        }
        return get_int32_ty();
    case types::type_kind::COMPTIME_FLOAT: return get_double_ty();
    case types::type_kind::VOID_:
    case types::type_kind::NORETURN:       return get_void_ty();
    case types::type_kind::POINTER:
    case types::type_kind::REFERENCE:      {
        // `&dyn I` / `^dyn I` is a fat pointer: `{ data: ptr, vtable: ptr }`.
        const auto referent{types::pointee_of(type)};
        if (referent && referent->get_kind() == types::type_kind::DYN) {
            return translate_dyn_fat_ptr();
        }
        if (types::is_fat_callable(type)) { return translate_dyn_fat_ptr(); }
        return get_ptr_ty();
    }
    case types::type_kind::FUNCTION:
        // A generic function's value is the environment its monomorphs read captures from
        if (type.is_generic_value()) {
            if (const auto env{type.get_generic_env()}) { return translate(*env); }
            return llvm::StructType::get(context_);
        }
        if (types::is_erased_fn(type)) { return translate_dyn_fat_ptr(); }
        return get_ptr_ty();
    case types::type_kind::NULLPTR: return get_ptr_ty();
    case types::type_kind::SLICE:   return translate_slice(type.get_data().as<types::slice>());
    case types::type_kind::ARRAY:   {
        auto* array_ty{translate_array(type.get_data().as<types::array>())};
        check_layout(type, array_ty);
        return array_ty;
    }
    case types::type_kind::VECTOR: {
        const auto& vec{type.get_data().as<types::vector>()};
        auto*       vector_ty{llvm::FixedVectorType::get(translate(vec.underlying),
                                                         static_cast<unsigned>(vec.len.count()))};
        check_layout(type, vector_ty);
        return vector_ty;
    }
    case types::type_kind::STRUCT:
        return translate_struct(type.get_data().as<types::struct_t>(), type);
    case types::type_kind::UNION:
        return translate_union(type.get_data().as<types::union_t>(), type);
    case types::type_kind::ENUM: return translate_enum(type.get_data().as<types::enum_t>());
    case types::type_kind::CLOSURE:
        return translate_closure(type.get_data().as<types::closure_t>(), type);
    case types::type_kind::DYN:   return translate_dyn_fat_ptr();
    case types::type_kind::FRAME: {
        const auto settled{types::frame_layout(type)};
        ASSERT(settled, "a frame reaches codegen only once its body is split");
        return translate(*settled);
    }
    case types::type_kind::OPAQUE:
    case types::type_kind::INTERFACE:
    case types::type_kind::TYPE:
    case types::type_kind::MODULE:
    case types::type_kind::LABEL:
    case types::type_kind::AUTO:      return get_void_ty();
    // An untyped `undefined` passed to an `auto` parameter carries nothing, like `void`
    case types::type_kind::UNDEFINED: return get_void_ty();
    // These should never survive to codegen; treat reaching here as an internal-compiler error.
    case types::type_kind::POISON:    UNREACHABLE("POISON type reached codegen");
    default: UNREACHABLE("Unhandled type kind in codegen::type_translator");
    }
}

auto type_translator::translate_function_type(const types::function& fn) -> llvm::FunctionType* {
    PROFILE_FUNCTION();
    auto*                    ret_ty{translate(fn.return_type)};
    std::vector<llvm::Type*> param_types;
    param_types.reserve(fn.params.size());
    for (const auto param : fn.params) {
        auto* p_ty{translate(*param)};
        if (!p_ty->isVoidTy()) { param_types.emplace_back(p_ty); }
    }
    return llvm::FunctionType::get(ret_ty, param_types, fn.is_variadic);
}

auto type_translator::translate_slice_type() -> llvm::StructType* {
    PROFILE_FUNCTION();
    const std::vector<llvm::Type*> elements{get_ptr_ty(), get_usize_ty()};
    return llvm::StructType::get(context_, elements);
}

auto type_translator::get_int8_ty() const noexcept -> llvm::IntegerType* {
    return llvm::Type::getInt8Ty(context_);
}

auto type_translator::get_int32_ty() const noexcept -> llvm::IntegerType* {
    return llvm::Type::getInt32Ty(context_);
}

auto type_translator::get_int64_ty() const noexcept -> llvm::IntegerType* {
    return llvm::Type::getInt64Ty(context_);
}

auto type_translator::get_int1_ty() const noexcept -> llvm::IntegerType* {
    return llvm::Type::getInt1Ty(context_);
}

auto type_translator::get_usize_ty() const noexcept -> llvm::IntegerType* {
    return llvm::IntegerType::get(context_, ptr_bits());
}

auto type_translator::get_float_ty() const noexcept -> llvm::Type* {
    return llvm::Type::getFloatTy(context_);
}

auto type_translator::get_double_ty() const noexcept -> llvm::Type* {
    return llvm::Type::getDoubleTy(context_);
}

auto type_translator::get_void_ty() const noexcept -> llvm::Type* {
    return llvm::Type::getVoidTy(context_);
}

auto type_translator::get_ptr_ty() const noexcept -> llvm::PointerType* {
    return llvm::PointerType::get(context_, 0);
}

auto type_translator::translate_slice(const types::slice&) -> llvm::Type* {
    PROFILE_FUNCTION();
    return translate_slice_type();
}

auto type_translator::translate_dyn_fat_ptr() -> llvm::StructType* {
    PROFILE_FUNCTION();
    return llvm::StructType::get(context_, {get_ptr_ty(), get_ptr_ty()});
}

auto type_translator::translate_array(const types::array& a) -> llvm::Type* {
    PROFILE_FUNCTION();
    // A sentinel-terminated array stores one extra element for the terminator
    return llvm::ArrayType::get(translate_slot(a.underlying),
                                a.len.count() + (a.null_terminated ? 1 : 0));
}

auto type_translator::translate_slot(const types::type& slot) -> llvm::Type* {
    // `translate` maps both to `void`, which isn't a sized LLVM type
    const auto kind{slot.get_kind()};
    if (kind == types::type_kind::TYPE || kind == types::type_kind::VOID_) {
        return llvm::StructType::get(context_);
    }
    return translate(slot);
}

auto type_translator::translate_struct(const types::struct_t& s, const types::type& original)
    -> llvm::Type* {
    PROFILE_FUNCTION();
    if (const auto it{struct_cache_.find(&original)}; it != struct_cache_.end()) {
        return it->second;
    }
    auto mut_invariant_key{original.get_key()};
    mut_invariant_key.set_mut(types::mut::CONSTANT);
    if (const auto it{struct_identity_cache_.find(mut_invariant_key)};
        it != struct_identity_cache_.end()) {
        struct_cache_[&original] = it->second;
        return it->second;
    }

    // A bit-packed `packed struct` is a bare backing integer, not an aggregate.
    if (s.is_bit_packed()) {
        const auto bits{types::packed_backing_bits(s, ptr_bits())};
        ASSERT(bits, "a bit-packed struct must have an eligible, in-range layout");
        auto* int_ty{llvm::IntegerType::get(context_, *bits)};
        struct_cache_[&original]                  = int_ty;
        struct_identity_cache_[mut_invariant_key] = int_ty;
        check_layout(original, int_ty);
        return int_ty;
    }

    auto* struct_ty{llvm::StructType::create(context_)};
    struct_cache_[&original]                  = struct_ty;
    struct_identity_cache_[mut_invariant_key] = struct_ty;

    std::vector<llvm::Type*> element_types;
    element_types.reserve(s.fields.size());
    for (const auto field : s.fields) { element_types.emplace_back(translate_slot(*field)); }
    set_struct_body(struct_ty, s, original, element_types);
    check_layout(original, struct_ty);
    return struct_ty;
}

auto type_translator::set_struct_body(llvm::StructType*            struct_ty,
                                      const types::struct_t&       s,
                                      const types::type&           original,
                                      gsl::span<llvm::Type* const> element_types) -> void {
    const auto       layout{target_layout()};
    const auto       placed{gir::struct_field_offsets(s, layout)};
    std::vector<u64> offsets{placed.begin(), placed.end()};
    set_padded_body(struct_ty,
                    element_types,
                    {.offsets   = offsets,
                     .size      = gir::size_of(original, layout),
                     .alignment = gir::align_of(original, layout)},
                    s.is_packed);
}

auto type_translator::set_padded_body(llvm::StructType*            struct_ty,
                                      gsl::span<llvm::Type* const> element_types,
                                      const placement&             wanted,
                                      bool                         is_packed) -> void {
    const auto& dl{module_.getDataLayout()};
    const auto  natural_of{
        [&](llvm::Type* ty) -> u64 { return is_packed ? 1 : f80_storage_align(module_, ty); }};
    u64 natural_alignment{1};
    for (auto* elem_ty : element_types) {
        natural_alignment = std::max(natural_alignment, natural_of(elem_ty));
    }

    // Elements go in memory order, which ghoti may have chosen apart from declaration order
    std::vector<usize> order(element_types.size());
    std::ranges::iota(order, usize{0});
    // A zero-sized element shares its offset with the next, so it goes before it
    std::ranges::stable_sort(order, {}, [&](usize i) {
        return std::pair{wanted.offsets[i], dl.getTypeAllocSize(element_types[i]).getFixedValue()};
    });
    const bool reordered{!std::ranges::is_sorted(order)};

    // Plain elements while LLVM's own placement can reach every offset, else a packed struct
    struct laid_out {
        padded_layout            layout;
        std::vector<llvm::Type*> elements;
    };
    const auto lay_out{[&](bool packed) -> stdx::option<laid_out> {
        laid_out   out{.layout   = {.field_indices = std::vector<u32>(element_types.size(), 0),
                                    .alignment     = wanted.alignment},
                       .elements = {}};
        u64        end{0};
        const auto pad_to{[&](u64 offset) {
            if (offset > end) {
                out.elements.emplace_back(llvm::ArrayType::get(get_int8_ty(), offset - end));
            }
            end = offset;
        }};
        for (const auto i : order) {
            auto*      elem_ty{element_types[i]};
            const auto natural{natural_of(elem_ty)};
            const auto placed{packed ? end : llvm::alignTo(end, natural)};
            // A soft `f80`'s storage aligns apart from LLVM's `x86_fp80`, so only packed keeps it
            if (placed > wanted.offsets[i] || wanted.offsets[i] % natural != 0 ||
                (!packed && dl.getABITypeAlign(elem_ty).value() != natural)) {
                return stdx::none;
            }
            end = placed;
            pad_to(wanted.offsets[i]);
            out.layout.field_indices[i] = static_cast<u32>(out.elements.size());
            out.elements.emplace_back(elem_ty);
            end = wanted.offsets[i] + dl.getTypeAllocSize(elem_ty).getFixedValue();
        }
        const auto total{packed ? end : llvm::alignTo(end, natural_alignment)};
        if (total > wanted.size || (!packed && wanted.size % natural_alignment != 0)) {
            return stdx::none;
        }
        end = total;
        pad_to(wanted.size);
        return out;
    }};

    auto       body{lay_out(false)};
    const bool packed{!body};
    if (packed) { body = lay_out(true); }
    ASSERT(body, "gir::layout places every element after the one before it");

    const bool padded{packed || reordered || body->elements.size() != element_types.size()};
    struct_ty->setBody(body->elements, is_packed || packed);
    // Recorded where order or padding moved the elements or an `@[align(n)]` raised what LLVM knows
    if (padded || wanted.alignment > natural_alignment) {
        padded_structs_.insert_or_assign(struct_ty, std::move(body->layout));
    }
}

auto type_translator::struct_field_index(llvm::Type* struct_ty, u32 field) const -> u32 {
    const auto it{padded_structs_.find(struct_ty)};
    return it == padded_structs_.end() ? field : it->second.field_indices[field];
}

auto type_translator::explicit_alignment_of(const types::type& type)
    -> stdx::option<types::alignment> {
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        return explicit_alignment_of(arr->underlying);
    }
    if (type.get_kind() != types::type_kind::STRUCT) { return stdx::none; }
    const auto it{padded_structs_.find(translate(type))};
    if (it == padded_structs_.end()) { return stdx::none; }
    return types::make_alignment(it->second.alignment);
}

auto type_translator::translate_union(const types::union_t& u, const types::type& original)
    -> llvm::Type* {
    PROFILE_FUNCTION();
    if (const auto it{union_cache_.find(&original)}; it != union_cache_.end()) {
        return it->second;
    }
    // See the matching comment in `translate_struct`
    auto mut_invariant_key{original.get_key()};
    mut_invariant_key.set_mut(types::mut::CONSTANT);
    if (!u.is_bit_packed()) {
        if (const auto it{union_identity_cache_.find(mut_invariant_key)};
            it != union_identity_cache_.end()) {
            union_cache_[&original] = it->second;
            return it->second;
        }
    }

    // A bit-packed `packed union` is a bare backing integer wide enough for its largest field.
    if (u.is_bit_packed()) {
        const auto bits{types::packed_union_backing_bits(u, ptr_bits())};
        ASSERT(bits, "a bit-packed union must have an eligible, in-range layout");
        auto* int_ty{llvm::IntegerType::get(context_, *bits)};
        union_cache_[&original] = int_ty;
        check_layout(original, int_ty);
        return int_ty;
    }

    // A union that keeps its tag in its payload's niche is that payload
    const auto layout{u.is_untagged ? stdx::option<gir::union_layout>{}
                                    : stdx::option<gir::union_layout>{union_layout_of(original)}};
    if (const auto filled{layout ? layout->tag.as_opt<gir::niche_filled>() : stdx::none}) {
        auto* scalar_ty{filled->at.is_pointer
                            ? static_cast<llvm::Type*>(get_ptr_ty())
                            : llvm::IntegerType::get(context_, filled->at.valid.bits)};
        auto* union_ty{with_scalar_type(
            translate_slot(*u.fields[filled->data_variant]), filled->at.offset, scalar_ty)};
        // Lowering tells an aggregate's value from its address by the value not being a pointer,
        // so a union that is one pointer stays a struct of it
        if (union_ty->isPointerTy()) {
            union_ty = llvm::StructType::get(context_, llvm::ArrayRef<llvm::Type*>{union_ty});
        }
        union_cache_[&original] = union_ty;
        check_layout(original, union_ty);
        return union_ty;
    }

    auto* union_ty{llvm::StructType::create(context_)};
    union_cache_[&original]                  = union_ty;
    union_identity_cache_[mut_invariant_key] = union_ty;
    if (u.is_untagged) {
        set_untagged_union_body(union_ty, u);
        check_layout(original, union_ty);
        return union_ty;
    }
    const auto  target{target_layout()};
    u64         max_size{0};
    u64         max_align{1};
    llvm::Type* most_aligned{nullptr};
    for (const auto field : u.fields) {
        if (field->get_kind() == types::type_kind::VOID_) { continue; }
        auto* field_ty{translate(*field)};
        if (field_ty && !field_ty->isVoidTy()) {
            max_size = std::max<u64>(max_size, gir::size_of(*field, target));
            if (const auto align{gir::align_of(*field, target)}; align > max_align) {
                max_align    = align;
                most_aligned = field_ty;
            }
        }
    }

    const auto               tag_bits{layout->tag.as<gir::separate_tag>().bits};
    auto*                    tag_ty{llvm::IntegerType::get(context_, tag_bits)};
    std::vector<llvm::Type*> elements;
    elements.emplace_back(tag_ty);
    if (max_size > 0) {
        elements.emplace_back(tagged_payload_type(max_size, max_align, most_aligned, tag_ty));
    }
    union_ty->setBody(elements);
    check_layout(original, union_ty);
    return union_ty;
}

// A `bool` is an `i1` that fills a byte, so a union that keeps spare byte values there widens it
auto type_translator::with_scalar_type(llvm::Type* ty, u64 offset, llvm::Type* scalar)
    -> llvm::Type* {
    const auto& dl{module_.getDataLayout()};
    if (auto* st{llvm::dyn_cast<llvm::StructType>(ty)}) {
        const auto* placed{dl.getStructLayout(st)};
        const auto  at{placed->getElementContainingOffset(offset)};
        auto*       inner{st->getElementType(at)};
        auto*       widened{with_scalar_type(inner, offset - placed->getElementOffset(at), scalar)};
        if (widened == inner) { return ty; }
        std::vector<llvm::Type*> elements{st->elements()};
        elements[at] = widened;
        return llvm::StructType::get(context_, elements, st->isPacked());
    }
    if (const auto* arr{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
        // The niche is in the first element, which the rest then follow
        auto* inner{arr->getElementType()};
        auto* widened{with_scalar_type(inner, offset, scalar)};
        if (widened == inner) { return ty; }
        if (arr->getNumElements() == 1) {
            return llvm::StructType::get(context_, llvm::ArrayRef<llvm::Type*>{widened});
        }
        return llvm::StructType::get(
            context_, {widened, llvm::ArrayType::get(inner, arr->getNumElements() - 1)});
    }
    return scalar;
}

auto type_translator::target_layout() const -> target::type_layout {
    const auto& triple{module_.getTargetTriple()};
    auto        layout{triple.getArch() != llvm::Triple::UnknownArch
                           ? target::type_layout::resolve(triple)
                           : target::type_layout::resolve(stdx::none)};
    layout.layout_seed = layout_seed_;
    return layout;
}

auto type_translator::union_layout_of(const types::type& type) -> gir::union_layout {
    if (const auto it{union_layouts_.find(&type)}; it != union_layouts_.end()) {
        return it->second;
    }
    const auto layout{gir::union_layout_of(type.get_data().as<types::union_t>(), target_layout())};
    union_layouts_.emplace(&type, layout);
    return layout;
}

// Byte storage while the tag's alignment suffices, otherwise words of the payload's alignment so
// the payload slot lands on an aligned offset
auto type_translator::tagged_payload_type(u64                size,
                                          u64                align,
                                          llvm::Type*        most_aligned,
                                          llvm::IntegerType* tag_ty) -> llvm::Type* {
    const auto& dl{module_.getDataLayout()};
    if (!most_aligned || align <= dl.getABITypeAlign(tag_ty).value()) {
        return llvm::ArrayType::get(get_int8_ty(), size);
    }
    auto* word{llvm::IntegerType::get(context_, static_cast<u32>(align * 8))};
    if (dl.getABITypeAlign(word).value() == align) {
        return llvm::ArrayType::get(word, llvm::divideCeil(size, align));
    }

    // No integer has this alignment, so the most aligned member carries it plus byte padding
    const auto member_size{dl.getTypeAllocSize(most_aligned).getFixedValue()};
    if (member_size >= size) { return most_aligned; }
    return llvm::StructType::get(
        context_, {most_aligned, llvm::ArrayType::get(get_int8_ty(), size - member_size)});
}

// Stores the member clang would (the most aligned, then the largest) plus tail padding, and
// records every member so the C ABI pass can classify all of them
auto type_translator::set_untagged_union_body(llvm::StructType* union_ty, const types::union_t& u)
    -> void {
    const auto               target{target_layout()};
    std::vector<llvm::Type*> members;
    llvm::Type*              storage{nullptr};
    u64                      storage_align{0};
    u64                      storage_size{0};
    u64                      align{1};
    u64                      size{0};
    for (const auto field : u.fields) {
        if (field->get_kind() == types::type_kind::VOID_) { continue; }
        auto* field_ty{translate(*field)};
        if (!field_ty || field_ty->isVoidTy()) { continue; }
        const auto field_size{static_cast<u64>(gir::size_of(*field, target))};
        if (field_size == 0) { continue; }
        const auto field_align{u.is_packed ? 1 : static_cast<u64>(gir::align_of(*field, target))};
        if (!storage || field_align > storage_align ||
            (field_align == storage_align && field_size > storage_size)) {
            storage       = field_ty;
            storage_align = field_align;
            storage_size  = field_size;
        }
        members.emplace_back(field_ty);
        align = std::max(align, field_align);
        size  = std::max(size, field_size);
    }

    if (!storage) {
        union_ty->setBody({llvm::ArrayType::get(get_int8_ty(), 1)});
        return;
    }
    std::vector<llvm::Type*> elements{storage};
    if (const auto total{llvm::alignTo(size, align)}; total > storage_size) {
        elements.emplace_back(llvm::ArrayType::get(get_int8_ty(), total - storage_size));
    }
    union_ty->setBody(elements, u.is_packed);
    union_members_.insert_or_assign(union_ty, std::move(members));
}

auto type_translator::memory_align_of(llvm::Type* ty) const -> u64 {
    const auto natural{f80_storage_align(module_, ty)};
    if (const auto* arr{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
        return std::max<u64>(natural, memory_align_of(arr->getElementType()));
    }
    const auto padded{padded_structs_.find(ty)};
    return padded == padded_structs_.end() ? natural : std::max(natural, padded->second.alignment);
}

auto type_translator::layout_disagreements(const types::type& type, llvm::Type* translated)
    -> std::vector<std::string> {
    std::vector<std::string> found;
    // A module with no target has LLVM's default data layout, which no target table describes
    if (!translated->isSized() ||
        module_.getTargetTriple().getArch() == llvm::Triple::UnknownArch) {
        return found;
    }
    const auto& dl{module_.getDataLayout()};
    const auto  layout{target_layout()};
    const auto  agree{[&](std::string_view what, u64 llvm_says, u64 ghoti_says) {
        if (llvm_says == ghoti_says) { return; }
        found.emplace_back(fmt::format("{}: LLVM {}, gir::layout {}", what, llvm_says, ghoti_says));
    }};
    agree("size", dl.getTypeAllocSize(translated).getFixedValue(), gir::size_of(type, layout));
    agree("alignment", memory_align_of(translated), gir::align_of(type, layout));

    auto* st{llvm::dyn_cast<llvm::StructType>(translated)};
    if (!st) { return found; }
    const auto* placed{dl.getStructLayout(st)};
    if (const auto s{type.get_data().as_opt<types::struct_t>()}) {
        const auto offsets{gir::struct_field_offsets(*s, layout)};
        for (u32 i{0}; i < s->fields.size(); ++i) {
            agree(fmt::format("offset of field {}", i),
                  placed->getElementOffset(struct_field_index(st, i)),
                  offsets[i]);
        }
    } else if (const auto c{type.get_data().as_opt<types::closure_t>()}) {
        const auto offsets{gir::closure_capture_offsets(*c, layout)};
        for (u32 i{0}; i < c->captures.size(); ++i) {
            agree(fmt::format("offset of capture {}", i),
                  placed->getElementOffset(struct_field_index(st, i)),
                  offsets[i]);
        }
    } else if (const auto u{type.get_data().as_opt<types::union_t>()};
               u && !u->is_untagged && st->getNumElements() == 2) {
        const auto union_layout{union_layout_of(type)};
        if (const auto tag{union_layout.tag.as_opt<gir::separate_tag>()}) {
            agree("payload offset", placed->getElementOffset(1), tag->payload_offset);
        }
    }
    return found;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static): a debug build reads the module
auto type_translator::check_layout(const types::type& type, llvm::Type* translated) -> void {
#ifndef NDEBUG
    const auto found{layout_disagreements(type, translated)};
    ASSERT(found.empty(),
           found.empty() ? std::string{}
                         : fmt::format("LLVM and gir::layout disagree on '{}' for '{}': {}",
                                       type.to_string(),
                                       module_.getTargetTriple().str(),
                                       fmt::join(found, "; ")));
#else
    DISCARD(type);
    DISCARD(translated);
#endif
}

auto type_translator::translate_enum(const types::enum_t& e) -> llvm::Type* {
    PROFILE_FUNCTION();
    return translate(e.underlying);
}

auto type_translator::translate_closure(const types::closure_t& c, const types::type& original)
    -> llvm::Type* {
    PROFILE_FUNCTION();
    if (const auto it{closure_cache_.find(&original)}; it != closure_cache_.end()) {
        return it->second;
    }

    auto* closure_ty{llvm::StructType::create(context_)};
    closure_cache_[&original] = closure_ty;

    const auto               layout{target_layout()};
    const auto               placed{gir::closure_capture_offsets(c, layout)};
    std::vector<u64>         offsets{placed.begin(), placed.end()};
    std::vector<llvm::Type*> element_types;
    element_types.reserve(c.captures.size());
    // A `void` capture still takes its slot, as an empty struct, so the indices hold
    for (const auto& capture : c.captures) {
        element_types.emplace_back(translate_slot(*capture.storage_type));
    }
    set_padded_body(closure_ty,
                    element_types,
                    {.offsets   = offsets,
                     .size      = gir::size_of(original, layout),
                     .alignment = gir::align_of(original, layout)},
                    false);
    check_layout(original, closure_ty);
    return closure_ty;
}

} // namespace ghoti::codegen
