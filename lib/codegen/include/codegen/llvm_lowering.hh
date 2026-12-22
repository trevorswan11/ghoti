#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/ConstantRange.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "codegen/aggregate_copy.hh"
#include "codegen/debug_info.hh"
#include "codegen/type_translator.hh"
#include "gir/const_value.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/module.hh"
#include "support/float_math.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/names.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::codegen {

class llvm_lowering {
  public:
    explicit llvm_lowering(llvm::LLVMContext& context,
                           std::string_view   module_name = "ghoti_module") noexcept;
    ~llvm_lowering() = default;
    MAKE_PINNED(llvm_lowering);

    auto lower(const gir::module_t& gir_mod) -> stdx::box<llvm::Module>;
    // The program's `main` becomes the internal `_ghoti_main` that `std/start.gh` calls, leaving
    // the C `main` symbol to the entry code
    auto lower_executable(const gir::module_t& gir_mod, std::string_view user_main_name = "main")
        -> stdx::box<llvm::Module>;
    auto lower_test_executable(const gir::module_t& gir_mod,
                               std::string_view user_main_name = "main") -> stdx::box<llvm::Module>;

    [[nodiscard]] static auto to_ir_string(const llvm::Module& mod) -> std::string;

    // Gives each function lowered from here on debug info, its types named as `names` names them
    auto enable_debug_info(bool                                      optimized,
                           stdx::option<const types::type_name_map&> names = stdx::none) -> void;

    [[nodiscard]] auto context(this auto&& self) noexcept -> auto& { return self.context_; }
    [[nodiscard]] auto module(this auto&& self) noexcept -> auto& { return *self.llvm_module_; }
    [[nodiscard]] auto builder() noexcept -> llvm::IRBuilder<>& { return builder_; }
    [[nodiscard]] auto types() noexcept -> type_translator& { return types_; }

    // The pool constant operands read from when values are lowered outside a module
    auto use_constants(const ip::pool& constants) noexcept -> void {
        constants_.emplace(constants);
    }
    auto set_local(gir::local_id id, llvm::Value* val) noexcept -> void { locals_[id] = val; }
    [[nodiscard]] auto get_local_opt(gir::local_id id) const noexcept
        -> stdx::option<llvm::Value*> {
        if (const auto it{locals_.find(id)}; it != locals_.end()) { return it->second; }
        return stdx::none;
    }

    auto clear_locals() noexcept -> void {
        locals_.clear();
        segment_blocks_.clear();
    }

    auto lower_string(const std::string&               str,
                      stdx::option<const types::type&> value_type,
                      stdx::option<const types::type&> expected_type) -> llvm::Value*;
    auto lower_constant(const gir::value&                val,
                        ip::index                        at,
                        stdx::option<const types::type&> expected_type) -> llvm::Value*;
    // The pool the module being lowered keeps its constants in
    [[nodiscard]] auto constants() const -> const ip::pool& {
        ASSERT(constants_, "Lowering a constant needs the intern pool that holds it");
        return *constants_;
    }
    auto lower_value(const gir::value&                val,
                     stdx::option<const types::type&> expected_type = stdx::none) -> llvm::Value*;
    auto lower_instruction(const gir::instruction& inst) -> void;

  private:
    // The one `panic_handler` call a function's arithmetic guards branch to
    struct guard_panic {
        gsl::not_null<llvm::BasicBlock*> block;
        gsl::not_null<llvm::PHINode*>    message;
        gsl::not_null<llvm::PHINode*>    length;
        gsl::not_null<llvm::PHINode*>    line;
        gsl::not_null<llvm::PHINode*>    column;
    };

  private:
    auto declare_function(const gir::function& fn) -> llvm::Function*;
    auto lower_function(const gir::function& fn) -> llvm::Function*;
    auto lower_global(const gir::global_decl& g) -> llvm::GlobalVariable*;
    // Emits one private constant `[N x ptr]` global per `(I, T)` `&dyn I` coercion in the module.
    auto lower_dyn_vtables(const gir::module_t& gir_mod) -> void;
    // A folded initializer the pool holds at `at`, as an LLVM constant of `ty`
    auto const_to_llvm(ip::index at, llvm::Type* ty) -> llvm::Constant*;
    // The address of a part of a global, or a `{ptr, len}` slice of elements from there
    auto part_address(const ip::address_value& addr, llvm::Type* ty) -> llvm::Constant*;
    // A known address with no symbol, its pointee kept in a private constant global
    auto               anonymous_pointee(gsl::span<const ip::index> pointee,
                                         const types::type&         type,
                                         llvm::Type*                ty) -> llvm::Constant*;
    [[nodiscard]] auto int_constant_of(ip::index at) const -> stdx::option<i128>;
    [[nodiscard]] auto is_aggregate_constant(ip::index at) const -> bool;
    [[nodiscard]] auto union_payload_bytes(ip::index at, usize size) const -> std::string;
    // `{fn, trampoline}` when a thin function constant initializes an erased `fn(...)` slot
    auto const_callable(std::string_view           fn_symbol,
                        stdx::option<types::type&> fn_type,
                        llvm::Type*                ty) -> llvm::Constant*;

    // Populates `reserved_symbols_` with every explicit `extern`/`export` link name in the module
    auto ensure_reserved_symbols() -> void;
    // A private, collision-free `__ghoti.<name>` symbol for an internal definition
    [[nodiscard]] auto private_symbol_name(std::string_view name) const -> std::string;
    auto               resolve_named_function(std::string_view ghoti_name) -> llvm::Function*;
    auto               resolve_named_constant(std::string_view name) -> llvm::Constant*;

    auto emit_alloca(const gir::instruction& inst) -> llvm::Value*;
    auto emit_load(const gir::instruction& inst) -> llvm::Value*;
    auto emit_store(const gir::instruction& inst) -> void;
    auto emit_get_element_ptr(const gir::instruction& inst) -> llvm::Value*;
    // The address a union instruction works through, spilling a union held by value
    auto union_address(const gir::instruction& inst) -> llvm::Value*;
    // The LLVM type a niche's scalar is loaded and stored as
    [[nodiscard]] auto niche_type(const gir::niche& at) -> llvm::Type*;
    // `value` as a constant of a niche's scalar
    [[nodiscard]] auto niche_constant(const gir::niche& at, u128 value) -> llvm::Constant*;
    // Where a niche's scalar lies in the union at `address`
    auto niche_address(llvm::Value* address, const gir::niche& at) -> llvm::Value*;
    // The active variant's index of a union whose tag is in a niche, as a `tag_ty`
    auto emit_niche_tag(const gir::instruction&  inst,
                        const gir::niche_filled& filled,
                        llvm::IntegerType*       tag_ty) -> llvm::Value*;
    // `value` as a `ty`, which differs from its own type only where a niche's scalar was widened
    [[nodiscard]] auto widened_constant(llvm::Constant* value, llvm::Type* ty) -> llvm::Constant*;
    // `whole` with the scalar at byte `offset` replaced by `scalar`
    [[nodiscard]] auto with_scalar_at(llvm::Constant* whole, u64 offset, llvm::Constant* scalar)
        -> llvm::Constant*;
    auto emit_union_tag(const gir::instruction& inst) -> llvm::Value*;
    auto emit_set_union_tag(const gir::instruction& inst) -> void;
    auto emit_union_payload_ptr(const gir::instruction& inst) -> llvm::Value*;
    auto emit_address_of(const gir::instruction& inst) -> llvm::Value*;
    auto emit_deref(const gir::instruction& inst) -> llvm::Value*;
    auto emit_global_addr(const gir::instruction& inst) -> llvm::Value*;

    auto emit_binary(const gir::instruction& inst) -> llvm::Value*;
    auto emit_unary(const gir::instruction& inst) -> llvm::Value*;
    auto emit_comparison(const gir::instruction& inst) -> llvm::Value*;
    auto emit_cast(const gir::instruction& inst) -> llvm::Value*;
    auto emit_const(const gir::instruction& inst) -> llvm::Value*;

    auto        emit_call(const gir::instruction& inst) -> llvm::Value*;
    static auto apply_call_modifier(ast::call_modifier modifier,
                                    llvm::BasicBlock&  block,
                                    llvm::Instruction* before) -> void;
    auto        emit_make_callable(const gir::instruction& inst) -> llvm::Value*;
    // `SPLAT`, `EXTRACT_LANE`, ... `REDUCE`
    auto emit_vector_op(const gir::instruction& inst) -> llvm::Value*;
    auto emit_repack(llvm::Value* from, llvm::Type* to) -> llvm::Value*;
    // The array `from` just loaded, loaded again as the vector `to` when their layouts agree
    auto reload_as_vector(llvm::Value* from, llvm::Type* to) -> llvm::Value*;
    auto emit_reduce(const gir::instruction& inst, llvm::Value* vec) -> llvm::Value*;
    // `scalar_op` applied to each lane of `operands` (all vectors of one length) in turn, for an
    // operation LLVM has no vector form of on this target
    auto emit_vector_overflow(syntax::builtin_t op, llvm::Value* a, llvm::Value* b, bool is_signed)
        -> std::pair<llvm::Value*, llvm::Value*>;
    auto scalarize(llvm::Type*                                                    result_ty,
                   llvm::ArrayRef<llvm::Value*>                                   operands,
                   llvm::function_ref<llvm::Value*(llvm::ArrayRef<llvm::Value*>)> scalar_op)
        -> llvm::Value*;

    // `signext`/`zeroext` for a narrow integer the target's C ABI extends, if any
    [[nodiscard]] auto integer_extension(const types::type& type)
        -> stdx::option<llvm::Attribute::AttrKind>;
    // `attrs` with the C ABI's extension on each narrow parameter (from `first_param`) and result
    [[nodiscard]] auto with_integer_extensions(llvm::AttributeList    attrs,
                                               const types::function& fn,
                                               u32 first_param = 0) -> llvm::AttributeList;
    // A valid range as LLVM's, none when it leaves no value out
    [[nodiscard]] static auto constant_range(const types::valid_range& valid)
        -> stdx::option<llvm::ConstantRange>;
    // The values an exhaustive enum's backing integer may hold
    [[nodiscard]] static auto enum_range(const types::type& type)
        -> stdx::option<llvm::ConstantRange>;
    // `attrs` with `nonnull` and the referent's `align` on each `&T` / `&mut T` parameter/result
    [[nodiscard]] auto with_reference_attributes(llvm::AttributeList    attrs,
                                                 const types::function& fn,
                                                 u32 first_param = 0) -> llvm::AttributeList;

    // `code(ctx, args...)` for an erased `fn(...)`: the thin signature with a leading `ctx: ptr`
    auto erased_code_type(const types::function& fn) -> llvm::FunctionType*;
    // One shared `(ctx, args...)` adapter per thin signature that calls `ctx` as the function
    auto get_or_create_fn_trampoline(const types::function& fn) -> llvm::Function*;
    // Loads a by-address aggregate argument (struct, slice, closure, callable) into a value
    [[nodiscard]] auto emit_pointer_offset(const gir::instruction& inst) -> llvm::Value*;
    [[nodiscard]] auto emit_va_arg(llvm::Value* list, llvm::Type* ty) -> llvm::Value*;
    [[nodiscard]] auto lane_align(const types::type& vector) const -> llvm::Align;
    [[nodiscard]] auto promote_c_variadic_arg(llvm::Value* arg_val, stdx::option<types::type&> type)
        -> llvm::Value*;
    auto load_aggregate_arg(const gir::value& op, llvm::Value* arg_val) -> llvm::Value*;
    auto emit_builtin_call(const gir::instruction& inst) -> llvm::Value*;
    // `@vectorLookup` through AArch64's `tbl`
    auto emit_neon_lookup(llvm::Value* table, llvm::Value* indices, u32 len) -> llvm::Value*;
    auto emit_inline_asm(const gir::instruction& inst) -> llvm::Value*;

    // Widens or narrows a `@clz`/`@ctz`/`@popCount` intrinsic result to the builtin's sema return
    // type
    auto fixup_bit_count_result(llvm::Value* res, stdx::option<types::type&> target)
        -> llvm::Value*;
    // `@byteSwap` of an integer or integer vector, widened a byte first when its byte count is odd
    auto emit_byte_swap(llvm::Value* value) -> llvm::Value*;

    // Describes the source variable the local `id` holds, if it is one, where it was just defined
    auto describe_variable(gir::local_id id) -> void;
    // Describes the known variables bound after `after` of `segment`'s instructions
    auto describe_constants(gir::segment_id segment, usize after) -> void;
    // The debug scope of the function's lexical block `block`, its subprogram for none
    [[nodiscard]] auto debug_scope(stdx::option<u32> block) -> llvm::DILocalScope&;
    auto               emit_ret(const gir::instruction& inst) -> void;
    auto               emit_goto(const gir::instruction& inst) -> void;
    auto               emit_cond_goto(const gir::instruction& inst) -> void;
    auto               emit_unreachable() -> void;

    // `@testFunctions()`
    auto emit_test_table() -> llvm::Value*;

    // The `__chkstk` / `___chkstk_ms` symbol name the x86 backend probes with on this
    // target (compiler_rt provides it), or `none` where nothing could
    [[nodiscard]] auto windows_stack_probe_symbol() const -> stdx::option<std::string_view>;
    auto               declare_functions(const gir::module_t& gir_mod) -> void;
    auto               lower_definitions(const gir::module_t& gir_mod) -> void;
    auto               finalize_runtime_support() -> void;
    auto               maybe_emit_mingw_main_stub() -> void;

    auto get_or_create_test_failed_flag() -> llvm::GlobalVariable*;
    auto get_or_create_test_skipped_flag() -> llvm::GlobalVariable*;
    // Set by a `@require` or `@skip` in a `@[testing]` helper until its test returns
    auto get_or_create_test_abort_flag() -> llvm::GlobalVariable*;
    auto define_test_take_skipped() -> void;
    // Returns from the function being lowered on a `@[testing]` helper's abort
    auto emit_testing_abort_return() -> void;
    // After a call to `callee`, returns too if a `@[testing]` callee aborted
    auto emit_testing_abort_check(const llvm::Function& callee) -> void;

    // A constant of the target's `usize` width (slice lengths, byte offsets)
    auto usize_const(u64 value) -> llvm::ConstantInt*;
    // A pointer or wide integer condition as an `i1` (non-null / non-zero)
    auto lower_truthiness(llvm::Value* value) -> llvm::Value*;
    // Branches to a fresh `<prefix>.fail` block (left as the insert point) when `cond` is false,
    // returning the `<prefix>.cont` block
    auto branch_to_failure(llvm::Value* cond, std::string_view prefix) -> llvm::BasicBlock*;
    // Calls a weak `builtin` context handler `handler(msg, loc: SourceLocation)`
    auto emit_context_handler_call(const gir::instruction& inst,
                                   std::string_view        handler_name,
                                   usize                   msg_idx,
                                   usize                   loc_idx) -> void;

    auto emit_lowered_panic(std::string_view message, const gir::instruction& inst) -> void;
    auto guard_panic_of(llvm::Function& fn) -> stdx::option<guard_panic&>;
    // `text` as a `[]u8` of type `slice_ty`
    auto text_slice(std::string_view text, llvm::Type* slice_ty) -> llvm::Value*;
    // The file `fn` is written in, else the root module's for code the compiler makes itself
    [[nodiscard]] auto source_file_of(stdx::option<const gir::function&> fn) const
        -> std::string_view;
    // Fills a `SourceLocation`'s `function` with the function being lowered, when it has one
    auto with_function(llvm::Value* location, llvm::StructType* location_ty) -> llvm::Value*;
    // `text` as an `Option([]u8)` of type `option_ty`, empty when there is none
    auto option_text(stdx::option<std::string_view> text, llvm::StructType* option_ty)
        -> llvm::Constant*;
    // A float `%`, by name where LLVM's `fmodl` would be another type's
    auto emit_frem(llvm::Value* lhs, llvm::Value* rhs) -> llvm::Value*;
    // `@sqrt`, `@sin`, ... on a runtime float
    auto emit_math_call(math_function function, llvm::Value* operand) -> llvm::Value*;
    auto emit_arith_guard(llvm::Value* bad, std::string_view message, const gir::instruction& inst)
        -> void;
    // A shift amount of any integer type, resized to `value`'s width. One past the range of
    // that width becomes the width itself, so it still reads as out of range
    auto fit_shift_amount(llvm::Value* value, llvm::Value* amount, bool amount_signed)
        -> llvm::Value*;
    // A zero divisor, and `MIN / -1` when signed, panic under runtime safety
    auto emit_division_guards(const gir::instruction& inst,
                              llvm::Value*            lhs,
                              llvm::Value*            rhs,
                              bool                    is_signed) -> void;
    auto emit_checked_arith(const gir::instruction& inst,
                            llvm::Value*            lhs,
                            llvm::Value*            rhs,
                            bool                    is_signed) -> llvm::Value*;
    auto emit_float_to_int_guard(const gir::instruction& inst,
                                 llvm::Value*            val,
                                 llvm::Type*             int_ty,
                                 bool                    is_signed) -> void;
    // Writes a placed call's result into its slot, noting it for the ABI passes
    auto place_call_result(const gir::instruction& inst, llvm::Value* result) -> void;
    auto emit_saturating_arith(const gir::instruction& inst,
                               llvm::Value*            lhs,
                               llvm::Value*            rhs,
                               bool                    is_signed) -> llvm::Value*;

  private:
    llvm::LLVMContext&                                        context_;
    stdx::box<llvm::Module>                                   llvm_module_;
    llvm::IRBuilder<>                                         builder_;
    type_translator                                           types_;
    ankerl::unordered_dense::map<gir::local_id, llvm::Value*> locals_;
    // The GIR function whose body is being lowered
    stdx::option<const gir::function&> lowering_fn_;
    stdx::nullable_box<debug_info>     debug_;
    // The subprogram of the function being lowered, when it has debug info
    stdx::option<llvm::DISubprogram&> scope_;
    // Each of the function's lexical blocks, made when something is first placed in it
    std::vector<llvm::DILocalScope*>                                   lexical_blocks_;
    ankerl::unordered_dense::map<gir::segment_id, llvm::BasicBlock*>   segment_blocks_;
    ankerl::unordered_dense::map<std::string_view, llvm::GlobalValue*> globals_;
    ankerl::unordered_dense::set<std::string>                          reserved_symbols_;
    ankerl::unordered_dense::map<llvm::FunctionType*, llvm::Function*> fn_trampolines_;
    ankerl::unordered_dense::map<llvm::Function*, guard_panic>         guard_panics_;
    // The calls and result slots GIR placed, for the ABI passes
    placement                          placed_;
    bool                               reserved_symbols_built_{false};
    bool                               is_executable_{false};
    stdx::option<const gir::module_t&> gir_module_;
    stdx::option<const ip::pool&>      constants_;
    std::string                        user_main_name_{"main"};
};

} // namespace ghoti::codegen
