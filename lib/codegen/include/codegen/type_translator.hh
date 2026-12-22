#pragma once

#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "codegen/c_abi.hh"
#include "gir/layout.hh"
#include "types/alignment.hh"
#include "types/type.hh"

namespace ghoti::codegen {

class type_translator {
  public:
    // `module`'s data layout is read for target-correct union sizing; needn't be final yet.
    explicit type_translator(llvm::LLVMContext& context, llvm::Module& module) noexcept
        : context_{context}, module_{module} {}
    ~type_translator() = default;
    MAKE_PINNED(type_translator);

    MAKE_DEDUCING_GETTER(context);
    [[nodiscard]] auto translate(const types::type& type) -> llvm::Type*;
    [[nodiscard]] auto translate_function_type(const types::function& fn) -> llvm::FunctionType*;
    [[nodiscard]] auto translate_slice_type() -> llvm::StructType*;
    [[nodiscard]] auto translate_dyn_fat_ptr() -> llvm::StructType*;

    [[nodiscard]] auto get_int8_ty() const noexcept -> llvm::IntegerType*;
    [[nodiscard]] auto get_int32_ty() const noexcept -> llvm::IntegerType*;
    [[nodiscard]] auto get_int64_ty() const noexcept -> llvm::IntegerType*;
    [[nodiscard]] auto get_int1_ty() const noexcept -> llvm::IntegerType*;
    // Pointer-width integer type, per the module's own target data layout.
    [[nodiscard]] auto get_usize_ty() const noexcept -> llvm::IntegerType*;
    [[nodiscard]] auto get_float_ty() const noexcept -> llvm::Type*;
    [[nodiscard]] auto get_double_ty() const noexcept -> llvm::Type*;
    [[nodiscard]] auto get_void_ty() const noexcept -> llvm::Type*;
    [[nodiscard]] auto get_ptr_ty() const noexcept -> llvm::PointerType*;

    // The LLVM element index of ghoti field `field` in `struct_ty`, past any inserted padding
    [[nodiscard]] auto struct_field_index(llvm::Type* struct_ty, u32 field) const -> u32;
    // A struct (or array of them) whose `@[align(n)]` fields raise its alignment past LLVM's
    [[nodiscard]] auto explicit_alignment_of(const types::type& type)
        -> stdx::option<types::alignment>;
    // `ty` with the scalar at byte `offset` typed as `scalar`, itself when it already is
    [[nodiscard]] auto with_scalar_type(llvm::Type* ty, u64 offset, llvm::Type* scalar)
        -> llvm::Type*;
    // How the tagged union `type` is laid out, worked out once per type
    [[nodiscard]] auto union_layout_of(const types::type& type) -> gir::union_layout;
    // The target's layout table: the module's triple, or the host's while it has none
    [[nodiscard]] auto target_layout() const -> target::type_layout;
    // `--randomize-layout`'s seed, which the layout table carries to every layout question
    auto set_layout_seed(stdx::option<u64> seed) noexcept -> void { layout_seed_ = seed; }
    [[nodiscard]] auto ptr_bits() const -> u32 {
        return static_cast<u32>(target_layout().ptr_bytes * 8);
    }
    [[nodiscard]] auto union_members() const noexcept -> const union_member_map& {
        return union_members_;
    }
    [[nodiscard]] auto padded_structs() const noexcept -> const padded_struct_map& {
        return padded_structs_;
    }
    // Where LLVM places `type`, lowered as `translated`, somewhere other than `gir::layout` does
    [[nodiscard]] auto layout_disagreements(const types::type& type, llvm::Type* translated)
        -> std::vector<std::string>;

  private:
    using type_cache_t =
        ankerl::unordered_dense::map<gsl::not_null<const types::type*>, llvm::Type*>;
    using aggregate_identity_cache_t = ankerl::unordered_dense::map<types::key_t, llvm::Type*>;

  private:
    auto translate_slice(const types::slice& s) -> llvm::Type*;
    auto translate_array(const types::array& a) -> llvm::Type*;
    // An array element or struct field: a zero-sized `void` / `type` one is an empty struct
    auto translate_slot(const types::type& slot) -> llvm::Type*;
    auto translate_struct(const types::struct_t& s, const types::type& original) -> llvm::Type*;
    auto set_struct_body(llvm::StructType*            struct_ty,
                         const types::struct_t&       s,
                         const types::type&           original,
                         gsl::span<llvm::Type* const> element_types) -> void;
    // Where `gir::layout` puts an aggregate's elements, and its whole size and alignment
    struct placement {
        gsl::span<const u64> offsets;
        u64                  size;
        u64                  alignment;
    };
    // Lays `element_types` out at `gir::layout`'s offsets, padding where LLVM's would differ
    auto set_padded_body(llvm::StructType*            struct_ty,
                         gsl::span<llvm::Type* const> element_types,
                         const placement&             wanted,
                         bool                         is_packed) -> void;
    auto translate_union(const types::union_t& u, const types::type& original) -> llvm::Type*;
    auto set_untagged_union_body(llvm::StructType* union_ty, const types::union_t& u) -> void;
    auto
    tagged_payload_type(u64 size, u64 align, llvm::Type* most_aligned, llvm::IntegerType* tag_ty)
        -> llvm::Type*;
    auto translate_enum(const types::enum_t& e) -> llvm::Type*;
    auto translate_closure(const types::closure_t& c, const types::type& original) -> llvm::Type*;
    // Debug builds assert that `layout_disagreements` finds none
    auto check_layout(const types::type& type, llvm::Type* translated) -> void;
    // `ty`'s alignment in memory: LLVM's own, raised by any `@[align(n)]` padding put in it
    [[nodiscard]] auto memory_align_of(llvm::Type* ty) const -> u64;

  private:
    llvm::LLVMContext&         context_;
    llvm::Module&              module_;
    type_cache_t               struct_cache_;
    type_cache_t               union_cache_;
    type_cache_t               closure_cache_;
    aggregate_identity_cache_t struct_identity_cache_;
    aggregate_identity_cache_t union_identity_cache_;

    padded_struct_map                                                  padded_structs_;
    stdx::option<u64>                                                   layout_seed_{};
    union_member_map                                                   union_members_;
    ankerl::unordered_dense::map<const types::type*, gir::union_layout> union_layouts_;
};

} // namespace ghoti::codegen
