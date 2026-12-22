#include "codegen/llvm_lowering.hh"

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/IntrinsicsAArch64.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/AtomicOrdering.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/MathExtras.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "codegen/aggregate_abi.hh"
#include "codegen/c_abi.hh"
#include "codegen/debug_info.hh"
#include "codegen/runtime_libcalls.hh"
#include "codegen/type_translator.hh"
#include "gir/const_value.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/module.hh"
#include "gir/segment.hh"
#include "gir/semantics.hh"
#include "module/module.hh"
#include "module/sema/side_tables.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/float_math.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/callables.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/names.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/valid_range.hh"
#include "types/vectors.hh"

namespace ghoti::codegen {

namespace {

// Marks a `@[testing]` helper so calls to it check whether it aborted its test
constexpr std::string_view TESTING_FN_ATTRIBUTE{"ghoti-testing"};

// Local symbols are invisible to the linker, and LLVM requires them to keep default visibility
auto apply_visibility(llvm::GlobalValue& value, stdx::option<ast::symbol_visibility> visibility)
    -> void {
    if (!visibility || value.hasLocalLinkage()) { return; }
    switch (*visibility) {
    case ast::symbol_visibility::DEFAULT:
        value.setVisibility(llvm::GlobalValue::DefaultVisibility);
        break;
    case ast::symbol_visibility::HIDDEN:
        value.setVisibility(llvm::GlobalValue::HiddenVisibility);
        break;
    case ast::symbol_visibility::PROTECTED:
        value.setVisibility(llvm::GlobalValue::ProtectedVisibility);
        break;
    }
}

// Any integer constant, or an enum's value, widened to 128 bits
[[nodiscard]] auto int_payload_of(const ip::value& constant) -> stdx::option<i128> {
    const auto& data{constant.data};
    if (const auto v{data.as_opt<i64>()}) { return static_cast<i128>(*v); }
    if (const auto v{data.as_opt<u64>()}) { return static_cast<i128>(*v); }
    if (const auto v{data.as_opt<i128>()}) { return *v; }
    if (const auto v{data.as_opt<u128>()}) { return static_cast<i128>(*v); }
    if (const auto e{data.as_opt<ip::enum_value>()}) { return e->value.to_i128(); }
    return stdx::none;
}

// The little-endian bytes of a scalar union payload, zero past its width
[[nodiscard]] auto union_payload_bytes(const ip::value& payload, usize size) -> std::string {
    std::string bytes(size, '\0');
    if (const auto iv{int_payload_of(payload)}) {
        const u64   v{static_cast<u64>(*iv)};
        const usize copy_len{std::min<usize>(sizeof(v), size)};
        std::memcpy(bytes.data(), &v, copy_len);
    } else if (const auto fv{payload.data.as_opt<f128>()}) {
        const auto format{payload.type ? types::float_format_of(*payload.type) : stdx::none};
        const auto encoded{fv->encode(format.value_or(float_format::DOUBLE))};
        const auto width{format_info(format.value_or(float_format::DOUBLE)).storage_bits};
        const std::array<u64, 2> words{encoded.low, encoded.high};
        const usize              copy_len{std::min<usize>(width / 8, size)};
        std::memcpy(bytes.data(), words.data(), copy_len);
    } else if (const auto bv{payload.data.as_opt<bool>()}) {
        if (size > 0) { bytes[0] = *bv ? 1 : 0; }
    }
    return bytes;
}

// Reads `source`'s bytes back as a constant of `ty` starting `offset` bytes in, one scalar at a
// time, with zeroes past its end
[[nodiscard]] auto
reinterpret_constant(llvm::Constant* source, llvm::Type* ty, u64 offset, const llvm::DataLayout& dl)
    -> llvm::Constant* {
    if (auto* st{llvm::dyn_cast<llvm::StructType>(ty)}) {
        const auto*                  layout{dl.getStructLayout(st)};
        std::vector<llvm::Constant*> elems;
        for (u32 i{0}; i < st->getNumElements(); ++i) {
            elems.emplace_back(reinterpret_constant(
                source, st->getElementType(i), offset + layout->getElementOffset(i), dl));
        }
        return llvm::ConstantStruct::get(st, elems);
    }
    if (auto* at{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
        const auto stride{dl.getTypeAllocSize(at->getElementType()).getFixedValue()};
        if (stride == 0) { return llvm::Constant::getNullValue(ty); }
        std::vector<llvm::Constant*> elems;
        for (u64 i{0}; i < at->getNumElements(); ++i) {
            elems.emplace_back(
                reinterpret_constant(source, at->getElementType(), offset + (i * stride), dl));
        }
        return llvm::ConstantArray::get(at, elems);
    }
    if (offset >= dl.getTypeAllocSize(source->getType()).getFixedValue()) {
        return llvm::Constant::getNullValue(ty);
    }
    auto* folded{llvm::ConstantFoldLoadFromConst(source, ty, llvm::APInt{64, offset}, dl)};
    if (!folded || llvm::isa<llvm::PoisonValue, llvm::UndefValue>(folded)) {
        return llvm::Constant::getNullValue(ty);
    }
    return folded;
}

// Which narrow integers a C caller extends to 32 bits for its callee.
// RV64 also sign-extends every 32-bit integer, unsigned ones included, to the full register
enum class narrow_int_rule : u8 {
    NONE,
    BOOL_ONLY,
    ALL,
    ALL_AND_RV64_WORD,
};

[[nodiscard]] auto narrow_int_rule_for(const llvm::Triple& triple) -> narrow_int_rule {
    if (triple.getArch() == llvm::Triple::x86_64) {
        return triple.isOSWindows() || triple.isUEFI() ? narrow_int_rule::BOOL_ONLY
                                                       : narrow_int_rule::ALL;
    }
    if (triple.isAArch64()) {
        return triple.isOSDarwin() ? narrow_int_rule::ALL : narrow_int_rule::NONE;
    }
    if (triple.isRISCV64()) { return narrow_int_rule::ALL_AND_RV64_WORD; }
    if (triple.getArch() == llvm::Triple::x86 || triple.isARM() || triple.isThumb() ||
        triple.isRISCV32()) {
        return narrow_int_rule::ALL;
    }
    return narrow_int_rule::NONE;
}

auto apply_fn_attributes(llvm::Function& llvm_fn, const sema::resolved_attributes& attributes)
    -> void {
    apply_visibility(llvm_fn, attributes.visibility);
    if (attributes.naked) { llvm_fn.addFnAttr(llvm::Attribute::Naked); }
    if (attributes.cold) { llvm_fn.addFnAttr(llvm::Attribute::Cold); }
    // Keeps loop-idiom recognition from turning a hand-written `memcpy` loop into a `memcpy` call
    if (attributes.no_builtins) { llvm_fn.addFnAttr("no-builtins"); }
    // Joined with the target's own features once the target machine is known
    if (!attributes.target_features.empty()) {
        llvm_fn.addFnAttr("ghoti-target-features",
                          fmt::format("{}", fmt::join(attributes.target_features, ",")));
    }
    if (attributes.alignment) {
        llvm_fn.setAlignment(llvm::Align{types::to_bytes(*attributes.alignment)});
    }
    if (!attributes.inlining) { return; }
    switch (*attributes.inlining) {
    case ast::inline_mode::ALWAYS:  llvm_fn.addFnAttr(llvm::Attribute::AlwaysInline); break;
    case ast::inline_mode::NEVER:   llvm_fn.addFnAttr(llvm::Attribute::NoInline); break;
    case ast::inline_mode::HINT:    llvm_fn.addFnAttr(llvm::Attribute::InlineHint); break;
    case ast::inline_mode::DEFAULT: break;
    }
}

// A `comptime_float` materializes as `f64`; a `comptime_int` as `i32`.
[[nodiscard]] auto materialized_is_float(types::type_kind k) noexcept -> bool {
    return types::is_float(k) || k == types::type_kind::COMPTIME_FLOAT;
}

// Neither `comptime_int` nor `comptime_float` has a concrete width/kind of its own
[[nodiscard]] auto is_untyped_comptime(types::type_kind k) noexcept -> bool {
    return k == types::type_kind::COMPTIME_INT || k == types::type_kind::COMPTIME_FLOAT;
}

[[nodiscard]] auto is_comptime_only_signature(const types::function& fn_data) noexcept -> bool {
    return fn_data.return_type.get_kind() == types::type_kind::TYPE;
}

// A function over compile-time-only values (`Option(type)`'s methods, say) has no runtime form
[[nodiscard]] auto is_comptime_only(const gir::function& fn) -> bool {
    const auto fn_data{types::signature_of(fn.get_type())};
    return fn.get_linkage() != gir::linkage::EXTERN && fn_data &&
           is_comptime_only_signature(*fn_data);
}

// The concrete peer type two operands should lower against, or none if both are
// `is_untyped_comptime`
[[nodiscard]] auto concrete_peer_type(stdx::option<types::type&> op0_ty,
                                      stdx::option<types::type&> op1_ty)
    -> stdx::option<types::type&> {
    if (op0_ty && !is_untyped_comptime(op0_ty->get_kind())) { return op0_ty; }
    if (op1_ty && !is_untyped_comptime(op1_ty->get_kind())) { return op1_ty; }
    return stdx::none;
}

[[nodiscard]] auto is_float_type(const gir::instruction&    inst,
                                 stdx::option<llvm::Value&> val) noexcept -> bool {
    // Any float (or `comptime_float`) operand or lane makes the operation floating point.
    for (const auto& op : inst.operands) {
        if (op.type && materialized_is_float(types::lane_type_of(*op.type).get_kind())) {
            return true;
        }
    }
    if (!inst.operands.empty() && inst.operands[0].type &&
        types::is_integer(types::lane_type_of(*inst.operands[0].type).get_kind())) {
        return false;
    }
    if (inst.type) { return materialized_is_float(types::lane_type_of(*inst.type).get_kind()); }
    return val && val->getType()->isFPOrFPVectorTy();
}

[[nodiscard]] auto comptime_operand_is_nonnegative(const ip::pool& constants, const gir::value& val)
    -> bool {
    if (const auto v{val.literal_opt<i64>(constants)}) { return *v >= 0; }
    if (const auto v{val.literal_opt<i128>(constants)}) { return *v >= 0; }
    return val.is_literal<u64>(constants) || val.is_literal<u128>(constants);
}

// A mask known to pick every lane
[[nodiscard]] auto is_all_lanes(const llvm::Value* mask) -> bool {
    const auto* constant{llvm::dyn_cast<llvm::Constant>(mask)};
    return constant && constant->isAllOnesValue();
}

[[nodiscard]] auto is_signed_type(const ip::pool& constants, const gir::instruction& inst) -> bool {
    if (!inst.operands.empty() && inst.operands[0].type &&
        inst.operands[0].type->get_kind() == types::type_kind::COMPTIME_INT) {
        // `comptime_int` alone carries no real signedness
        for (const auto& op : inst.operands | std::views::drop(1)) {
            if (op.type && op.type->get_kind() != types::type_kind::COMPTIME_INT) {
                return types::is_signed_integer(*op.type);
            }
        }
        return !std::ranges::all_of(inst.operands, [&constants](const auto& op) {
            return comptime_operand_is_nonnegative(constants, op);
        });
    }
    if (!inst.operands.empty() && inst.operands[0].type) {
        return types::is_signed_integer(types::lane_type_of(*inst.operands[0].type));
    }
    if (inst.type) { return types::is_signed_integer(types::lane_type_of(*inst.type)); }
    return false;
}

// Build an integer constant of `ty`'s width from a full 128-bit value. A signed value keeps its
// sign in a type wider than 128 bits
[[nodiscard]] auto wide_int_constant(u128 v, llvm::Type* ty, bool is_signed) -> llvm::Constant* {
    const std::array<u64, 2> words{static_cast<u64>(v), static_cast<u64>(v >> 64)};
    const llvm::APInt        value{128, words};
    const auto               width{ty->getIntegerBitWidth()};
    return llvm::ConstantInt::get(ty->getContext(),
                                  is_signed ? value.sextOrTrunc(width) : value.zextOrTrunc(width));
}

// An integer-valued constant whose GIR type is a pointer must materialize as an `inttoptr` constant
[[nodiscard]] auto int_or_ptr_constant(u128 bits, llvm::Type* ty, bool is_signed = false)
    -> llvm::Constant* {
    // `u0`'s only value
    if (ty->isStructTy()) { return llvm::ConstantAggregateZero::get(ty); }
    if (!ty->isPointerTy()) { return wide_int_constant(bits, ty, is_signed); }
    if (bits == 0) { return llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(ty)); }
    auto* int_ty{llvm::Type::getInt64Ty(ty->getContext())};
    return llvm::ConstantExpr::getIntToPtr(wide_int_constant(bits, int_ty, is_signed), ty);
}

// The float constant of `ty` (or its elements) nearest to `value`
// `half` and vectors read as `f32`, which LLVM's own names already serve
[[nodiscard]] auto llvm_float_format(const llvm::Type* vector_or_scalar) -> float_format {
    const auto* type{vector_or_scalar->getScalarType()};
    return type->isFP128Ty()      ? float_format::QUAD
           : type->isX86_FP80Ty() ? float_format::X87
           : type->isDoubleTy()   ? float_format::DOUBLE
                                  : float_format::SINGLE;
}

[[nodiscard]] auto float_constant(f128 value, llvm::Type* ty) -> llvm::Constant* {
    auto* scalar_ty{ty->getScalarType()};
    VERIFY(scalar_ty->isFloatingPointTy(), "A float payload must lower to a float type");
    // `APFloat::convert` quiets a signaling NaN, so a NaN is built from its exact encoding
    if (value.is_nan() && !scalar_ty->isPPC_FP128Ty() && !scalar_ty->isBFloatTy()) {
        const auto               format{scalar_ty->isHalfTy() ? float_format::HALF
                                                              : llvm_float_format(scalar_ty)};
        const auto               bits{value.encode(format)};
        const std::array<u64, 2> nan_words{bits.low, bits.high};
        const auto width{static_cast<u32>(scalar_ty->getPrimitiveSizeInBits().getFixedValue())};
        const llvm::APFloat nan{scalar_ty->getFltSemantics(), llvm::APInt{width, nan_words}};
        return llvm::ConstantFP::get(ty, nan);
    }
    const std::array<u64, 2> words{value.bits().low, value.bits().high};
    llvm::APFloat            converted{llvm::APFloat::IEEEquad(), llvm::APInt{128, words}};
    bool                     loses_info{false};
    DISCARD(converted.convert(
        scalar_ty->getFltSemantics(), llvm::APFloat::rmNearestTiesToEven, &loses_info));
    return llvm::ConstantFP::get(ty, converted);
}

enum class memory_order_t : u8 { // Mirrors builtin.gh.inc
    relaxed = 0,
    acquire = 1,
    release = 2,
    acq_rel = 3,
    seq_cst = 4,
};

// `ord` is a `MemoryOrder` enum ordinal as folded from the atomic builtin
[[nodiscard]] auto to_llvm_ordering(u8 ord) noexcept -> llvm::AtomicOrdering {
    switch (static_cast<memory_order_t>(ord)) {
    case memory_order_t::relaxed: return llvm::AtomicOrdering::Monotonic;
    case memory_order_t::acquire: return llvm::AtomicOrdering::Acquire;
    case memory_order_t::release: return llvm::AtomicOrdering::Release;
    case memory_order_t::acq_rel: return llvm::AtomicOrdering::AcquireRelease;
    case memory_order_t::seq_cst:
    default:                      return llvm::AtomicOrdering::SequentiallyConsistent;
    }
}

enum class atomic_rmw_op_t : u8 { // Mirrors builtin.gh.inc
    xchg = 0,
    add  = 1,
    sub  = 2,
    band = 3,
    nand = 4,
    bor  = 5,
    bxor = 6,
    max  = 7,
    min  = 8,
    umax = 9,
    umin = 10,
};

// An atomic access's size as its alignment, which is what `atomicrmw`/`cmpxchg` assume
[[nodiscard]] auto natural_atomic_align(const llvm::Module& module, llvm::Type* type)
    -> llvm::Align {
    return llvm::Align{llvm::PowerOf2Ceil(module.getDataLayout().getTypeStoreSize(type))};
}

// `op` is an `AtomicRmwOp` enum ordinal

[[nodiscard]] auto to_llvm_rmw_op(u8 op) noexcept -> llvm::AtomicRMWInst::BinOp {
    using Op = llvm::AtomicRMWInst::BinOp;
    switch (static_cast<atomic_rmw_op_t>(op)) {
    case atomic_rmw_op_t::xchg: return Op::Xchg;
    case atomic_rmw_op_t::add:  return Op::Add;
    case atomic_rmw_op_t::sub:  return Op::Sub;
    case atomic_rmw_op_t::band: return Op::And;
    case atomic_rmw_op_t::nand: return Op::Nand;
    case atomic_rmw_op_t::bor:  return Op::Or;
    case atomic_rmw_op_t::bxor: return Op::Xor;
    case atomic_rmw_op_t::max:  return Op::Max;
    case atomic_rmw_op_t::min:  return Op::Min;
    case atomic_rmw_op_t::umax: return Op::UMax;
    case atomic_rmw_op_t::umin:
    default:                    return Op::UMin;
    }
}

} // namespace

// The alignment of a vector's lane, which masked and indexed memory operations keep
auto llvm_lowering::lane_align(const types::type& vector) const -> llvm::Align {
    return llvm::Align{gir::align_of(types::lane_type_of(vector), types_.target_layout())};
}

llvm_lowering::llvm_lowering(llvm::LLVMContext& context, std::string_view module_name) noexcept
    : context_{context}, llvm_module_{stdx::make_box<llvm::Module>(module_name, context_)},
      builder_{context_}, types_{context_, *llvm_module_} {}

auto llvm_lowering::enable_debug_info(bool                                      optimized,
                                      stdx::option<const types::type_name_map&> names) -> void {
    debug_ = stdx::make_nullable_box<debug_info>(
        *llvm_module_, llvm_module_->getName(), optimized, types_, names);
}

auto llvm_lowering::to_ir_string(const llvm::Module& mod) -> std::string {
    PROFILE_FUNCTION();
    std::string              out;
    llvm::raw_string_ostream os{out};
    mod.print(os, nullptr);
    return out;
}

// Every function is declared up front so bodies and vtables can reference any of them
auto llvm_lowering::declare_functions(const gir::module_t& gir_mod) -> void {
    PROFILE_SCOPE("llvm_lowering: declare functions");
    for (const auto fn : gir_mod.get_functions()) {
        if (!is_comptime_only(*fn)) { declare_function(*fn); }
    }
}

auto llvm_lowering::lower_definitions(const gir::module_t& gir_mod) -> void {
    {
        PROFILE_SCOPE("llvm_lowering: lower vtables");
        lower_dyn_vtables(gir_mod);
    }
    {
        PROFILE_SCOPE("llvm_lowering: lower globals");
        for (const auto global : gir_mod.get_globals()) { lower_global(*global); }
    }
    {
        PROFILE_SCOPE("llvm_lowering: lower functions");
        for (const auto fn : gir_mod.get_functions()) {
            if (!is_comptime_only(*fn)) { lower_function(*fn); }
        }
    }
}

auto llvm_lowering::lower(const gir::module_t& gir_mod) -> stdx::box<llvm::Module> {
    PROFILE_FUNCTION();
    gir_module_.emplace(gir_mod);
    constants_.emplace(gir_mod.constants());
    declare_functions(gir_mod);
    lower_definitions(gir_mod);
    finalize_runtime_support();
    return std::move(llvm_module_);
}

auto llvm_lowering::finalize_runtime_support() -> void {
    lower_c_abi(*llvm_module_, placed_, types_.union_members(), types_.padded_structs());
    lower_large_aggregates(*llvm_module_, placed_);
    maybe_emit_mingw_main_stub();
    // ghoti never unwinds; without this, ARM EHABI references libgcc's `__aeabi_unwind_cpp_pr*`
    for (auto& fn : *llvm_module_) { fn.addFnAttr(llvm::Attribute::NoUnwind); }
    if (debug_) { debug_->finalize(); }
}

// MinGW codegen calls `__main` from `main`; this weak stub gives way to a linked runtime's own
auto llvm_lowering::maybe_emit_mingw_main_stub() -> void {
    const llvm::Triple triple{llvm_module_->getTargetTriple()};
    if (!triple.isWindowsGNUEnvironment() || llvm_module_->getFunction("__main")) { return; }
    const auto* main_fn{llvm_module_->getFunction("main")};
    if (!main_fn || main_fn->isDeclaration()) { return; }

    auto*             stub_ty{llvm::FunctionType::get(llvm::Type::getVoidTy(context_), false)};
    auto*             stub{llvm::Function::Create(
        stub_ty, llvm::Function::WeakAnyLinkage, "__main", llvm_module_.get())};
    llvm::IRBuilder<> stub_builder{llvm::BasicBlock::Create(context_, "entry", stub)};
    stub_builder.CreateRetVoid();
    llvm::appendToUsed(*llvm_module_, {stub});
}

auto llvm_lowering::lower_dyn_vtables(const gir::module_t& gir_mod) -> void {
    PROFILE_FUNCTION();
    auto* ptr_ty{types_.get_ptr_ty()};
    // Every table is declared first, as a slot past the methods holds another table's address
    std::vector<std::pair<const mod::dyn_vtable*, llvm::GlobalVariable*>> declared;
    for (const auto& vt : gir_mod.get_ast_module().dyn_vtables) {
        if (llvm_module_->getNamedGlobal(vt.symbol)) { continue; }
        // `@dynCast` tells types apart by their table's address, so an empty one still takes a slot
        auto* arr_ty{llvm::ArrayType::get(ptr_ty, std::max<usize>(1, vt.slots.size()))};
        declared.emplace_back(&vt,
                              new llvm::GlobalVariable(*llvm_module_,
                                                       arr_ty,
                                                       true,
                                                       llvm::GlobalValue::InternalLinkage,
                                                       nullptr,
                                                       vt.symbol));
    }
    for (const auto& [vt, global] : declared) {
        std::vector<llvm::Constant*> slots;
        slots.reserve(vt->slots.size());
        for (const auto& name : vt->slots) {
            if (auto* fn{llvm_module_->getFunction(name)}) {
                slots.emplace_back(fn);
            } else if (auto* table{name.empty() ? nullptr : llvm_module_->getNamedGlobal(name)}) {
                slots.emplace_back(table);
            } else {
                slots.emplace_back(llvm::ConstantPointerNull::get(ptr_ty));
            }
        }
        if (slots.empty()) { slots.emplace_back(llvm::ConstantPointerNull::get(ptr_ty)); }
        global->setInitializer(
            llvm::ConstantArray::get(llvm::cast<llvm::ArrayType>(global->getValueType()), slots));
    }
}

auto llvm_lowering::lower_executable(const gir::module_t& gir_mod, std::string_view user_main_name)
    -> stdx::box<llvm::Module> {
    PROFILE_FUNCTION();
    is_executable_  = true;
    user_main_name_ = user_main_name;
    gir_module_.emplace(gir_mod);
    constants_.emplace(gir_mod.constants());
    declare_functions(gir_mod);
    lower_definitions(gir_mod);
    finalize_runtime_support();
    return std::move(llvm_module_);
}

auto llvm_lowering::windows_stack_probe_symbol() const -> stdx::option<std::string_view> {
    const llvm::Triple triple{llvm_module_->getTargetTriple()};
    if (!triple.isOSWindows()) { return stdx::none; }
    if (triple.getArch() == llvm::Triple::x86_64) {
        return triple.isOSCygMing() ? "___chkstk_ms" : "__chkstk";
    }
    if (triple.getArch() == llvm::Triple::x86) {
        return triple.isOSCygMing() ? "_alloca" : "_chkstk";
    }
    return stdx::none;
}

auto llvm_lowering::usize_const(u64 value) -> llvm::ConstantInt* {
    return llvm::ConstantInt::get(types_.get_usize_ty(), value);
}

auto llvm_lowering::lower_test_executable(const gir::module_t& gir_mod,
                                          std::string_view     user_main_name)
    -> stdx::box<llvm::Module> {
    PROFILE_FUNCTION();
    is_executable_  = true;
    user_main_name_ = user_main_name;
    gir_module_.emplace(gir_mod);
    constants_.emplace(gir_mod.constants());
    declare_functions(gir_mod);
    define_test_take_skipped();
    lower_definitions(gir_mod);
    finalize_runtime_support();
    return std::move(llvm_module_);
}

// `@testFunctions()`: a `[]builtin.Test` over every test function, built once
auto llvm_lowering::emit_test_table() -> llvm::Value* {
    PROFILE_FUNCTION();
    auto* slice_ty{types_.translate_slice_type()};
    if (auto* table{llvm_module_->getGlobalVariable("__ghoti_tests_slice", true)}) {
        return builder_.CreateLoad(slice_ty, table, "tests.slice");
    }

    // Mirrors `builtin.SourceLocation`; its `function: Option([:0]u8)` is laid out as the slice
    auto* option_ty{slice_ty};
    auto* loc_struct_ty{llvm::StructType::get(
        context_, {slice_ty, types_.get_int32_ty(), types_.get_int32_ty(), option_ty})};
    // Mirrors `builtin.Test { name: []u8, loc: SourceLocation, func: extern fn(): bool }`
    auto* test_struct_ty{
        llvm::StructType::get(context_, {slice_ty, loc_struct_ty, types_.get_ptr_ty()})};

    const auto& test_fns{gir_module_->get_test_functions()};
    const auto  test_count{test_fns.size()};

    const auto string_slice{[&](std::string_view text, std::string_view name) {
        auto* data{llvm::ConstantDataArray::getString(context_, text, false)};
        auto* gvar{new llvm::GlobalVariable(
            *llvm_module_, data->getType(), true, llvm::GlobalValue::InternalLinkage, data, name)};
        return llvm::ConstantStruct::get(
            slice_ty, {gvar, llvm::ConstantInt::get(types_.get_usize_ty(), text.size())});
    }};

    std::vector<llvm::Constant*> descriptors;
    descriptors.reserve(test_count);
    for (usize i{0}; i < test_count; ++i) {
        const auto fn{test_fns[i]};
        auto*      test_llvm_fn{llvm_module_->getFunction(fn->get_name())};
        ASSERT(test_llvm_fn, "Test function must already be declared before the test table");

        const auto& desc{fn->get_test_desc().empty() ? fn->get_name() : fn->get_test_desc()};
        const auto  file{source_file_of(*fn)};
        auto*       line{llvm::ConstantInt::get(types_.get_int32_ty(), fn->get_line())};
        auto*       col{llvm::ConstantInt::get(types_.get_int32_ty(), fn->get_column())};
        auto* loc{llvm::ConstantStruct::get(loc_struct_ty,
                                            {string_slice(file, fmt::format("str.test_file.{}", i)),
                                             line,
                                             col,
                                             option_text(fn->get_qualified_name(), option_ty)})};
        descriptors.emplace_back(llvm::ConstantStruct::get(
            test_struct_ty,
            {string_slice(desc, fmt::format("str.test_name.{}", i)), loc, test_llvm_fn}));
    }

    auto* array_ty{llvm::ArrayType::get(test_struct_ty, std::max(test_count, usize{1}))};
    auto* array_init{test_count > 0 ? llvm::ConstantArray::get(array_ty, descriptors)
                                    : llvm::ConstantAggregateZero::get(array_ty)};
    auto* array{new llvm::GlobalVariable(*llvm_module_,
                                         array_ty,
                                         true,
                                         llvm::GlobalValue::InternalLinkage,
                                         array_init,
                                         "__ghoti_tests_data")};
    auto* table{new llvm::GlobalVariable(
        *llvm_module_,
        slice_ty,
        true,
        llvm::GlobalValue::InternalLinkage,
        llvm::ConstantStruct::get(
            slice_ty, {array, llvm::ConstantInt::get(types_.get_usize_ty(), test_count)}),
        "__ghoti_tests_slice")};
    return builder_.CreateLoad(slice_ty, table, "tests.slice");
}

auto llvm_lowering::get_or_create_test_failed_flag() -> llvm::GlobalVariable* {
    PROFILE_FUNCTION();
    if (auto* gvar{llvm_module_->getGlobalVariable("__ghoti_test_failed", true)}) { return gvar; }
    return new llvm::GlobalVariable(*llvm_module_,
                                    builder_.getInt1Ty(),
                                    false,
                                    llvm::GlobalValue::InternalLinkage,
                                    builder_.getInt1(false),
                                    "__ghoti_test_failed");
}

auto llvm_lowering::get_or_create_test_skipped_flag() -> llvm::GlobalVariable* {
    PROFILE_FUNCTION();
    if (auto* gvar{llvm_module_->getGlobalVariable("__ghoti_test_skipped", true)}) { return gvar; }
    return new llvm::GlobalVariable(*llvm_module_,
                                    builder_.getInt1Ty(),
                                    false,
                                    llvm::GlobalValue::InternalLinkage,
                                    builder_.getInt1(false),
                                    "__ghoti_test_skipped");
}

auto llvm_lowering::get_or_create_test_abort_flag() -> llvm::GlobalVariable* {
    PROFILE_FUNCTION();
    if (auto* gvar{llvm_module_->getGlobalVariable("__ghoti_test_aborted", true)}) { return gvar; }
    return new llvm::GlobalVariable(*llvm_module_,
                                    builder_.getInt1Ty(),
                                    false,
                                    llvm::GlobalValue::InternalLinkage,
                                    builder_.getInt1(false),
                                    "__ghoti_test_aborted");
}

auto llvm_lowering::emit_testing_abort_return() -> void {
    auto* ret_ty{builder_.GetInsertBlock()->getParent()->getReturnType()};
    if (ret_ty->isVoidTy()) {
        builder_.CreateRetVoid();
    } else if (lowering_fn_ && lowering_fn_->get_is_test()) {
        // The test's own result folds in the failed flag, so a skip passes and a require fails
        builder_.CreateRet(builder_.getInt1(true));
    } else {
        // The caller returns too without reading the value
        builder_.CreateRet(llvm::PoisonValue::get(ret_ty));
    }
}

auto llvm_lowering::emit_testing_abort_check(const llvm::Function& callee) -> void {
    if (!callee.hasFnAttribute(TESTING_FN_ATTRIBUTE) || !lowering_fn_ ||
        (!lowering_fn_->get_is_test() && !lowering_fn_->get_attributes().testing)) {
        return;
    }
    auto* fn{builder_.GetInsertBlock()->getParent()};
    auto* aborted{builder_.CreateLoad(builder_.getInt1Ty(), get_or_create_test_abort_flag())};
    auto* abort_bb{llvm::BasicBlock::Create(context_, "test.abort", fn)};
    auto* cont_bb{llvm::BasicBlock::Create(context_, "test.continue", fn)};
    builder_.CreateCondBr(aborted, abort_bb, cont_bb);
    builder_.SetInsertPoint(abort_bb);
    emit_testing_abort_return();
    builder_.SetInsertPoint(cont_bb);
}

auto llvm_lowering::define_test_take_skipped() -> void {
    PROFILE_FUNCTION();
    auto* i1_ty{builder_.getInt1Ty()};
    auto* fn{llvm_module_->getFunction("__ghoti_test_take_skipped")};
    if (!fn) {
        auto* fn_ty{llvm::FunctionType::get(i1_ty, {}, false)};
        fn = llvm::Function::Create(fn_ty,
                                    llvm::Function::InternalLinkage,
                                    "__ghoti_test_take_skipped",
                                    llvm_module_.get());
    } else {
        fn->setLinkage(llvm::Function::InternalLinkage);
    }
    if (!fn->empty()) { return; }

    auto*             bb{llvm::BasicBlock::Create(context_, "entry", fn)};
    llvm::IRBuilder<> b{bb};
    auto*             flag{get_or_create_test_skipped_flag()};
    auto*             was_skipped{b.CreateLoad(i1_ty, flag, "skipped")};
    b.CreateStore(b.getInt1(false), flag);
    b.CreateRet(was_skipped);
}

auto llvm_lowering::lower_truthiness(llvm::Value* value) -> llvm::Value* {
    auto* type{value->getType()};
    if (type->isPointerTy()) {
        return builder_.CreateICmpNE(
            value, llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(type)), "tobool");
    }
    if (type->isIntegerTy() && type->getIntegerBitWidth() != 1) {
        return builder_.CreateICmpNE(value, llvm::Constant::getNullValue(type), "tobool");
    }
    return value;
}

auto llvm_lowering::branch_to_failure(llvm::Value* cond, std::string_view prefix)
    -> llvm::BasicBlock* {
    auto* cur_fn{builder_.GetInsertBlock()->getParent()};
    auto* fail_bb{llvm::BasicBlock::Create(context_, fmt::format("{}.fail", prefix), cur_fn)};
    auto* cont_bb{llvm::BasicBlock::Create(context_, fmt::format("{}.cont", prefix), cur_fn)};
    builder_.CreateCondBr(cond, cont_bb, fail_bb);
    builder_.SetInsertPoint(fail_bb);
    return cont_bb;
}

auto llvm_lowering::emit_context_handler_call(const gir::instruction& inst,
                                              std::string_view        handler_name,
                                              usize                   msg_idx,
                                              usize                   loc_idx) -> void {
    PROFILE_FUNCTION();
    auto* handler_fn{llvm_module_->getFunction(handler_name)};
    if (!handler_fn) { return; }

    auto* fn_ty{handler_fn->getFunctionType()};
    if (fn_ty->getNumParams() != 2) { return; }
    if (msg_idx >= inst.operands.size() || loc_idx + 2 >= inst.operands.size()) { return; }

    const auto make_arg{[&](const gir::value& op, llvm::Type* param_ty) -> llvm::Value* {
        if (const auto str{op.literal_opt<std::string>(constants())}) {
            // A raw string operand (`file`, `msg`) becomes a `[]u8` slice `{ ptr, len }`.
            auto* gstr{builder_.CreateGlobalString(*str, "ch.str")};
            if (param_ty->isStructTy()) {
                llvm::Value* slice{llvm::UndefValue::get(param_ty)};
                slice = builder_.CreateInsertValue(
                    slice, gstr, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
                slice = builder_.CreateInsertValue(slice,
                                                   usize_const(str->size()),
                                                   {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
                return slice;
            }
            return gstr;
        }

        auto* v{lower_value(op)};
        if (v && v->getType() != param_ty && v->getType()->isIntegerTy() &&
            param_ty->isIntegerTy()) {
            v = builder_.CreateZExtOrTrunc(v, param_ty);
        }
        return v;
    }};

    auto* msg_arg{make_arg(inst.operands[msg_idx], fn_ty->getParamType(0))};
    if (!msg_arg) { return; }

    // A tracked function passes its caller's whole location after everything else
    const auto whole_idx{std::max(msg_idx, loc_idx + 2) + 1};
    if (whole_idx < inst.operands.size()) {
        if (auto* whole{lower_value(inst.operands[whole_idx])}) {
            builder_.CreateCall(handler_fn, {msg_arg, whole})
                ->setCallingConv(handler_fn->getCallingConv());
            return;
        }
    }

    auto* loc_ty{llvm::cast<llvm::StructType>(fn_ty->getParamType(1))};
    auto* file_arg{make_arg(inst.operands[loc_idx], loc_ty->getElementType(0))};
    auto* line_v{lower_value(inst.operands[loc_idx + 1])};
    auto* col_v{lower_value(inst.operands[loc_idx + 2])};
    if (!file_arg || !line_v || !col_v) { return; }

    llvm::Value* loc_arg{llvm::UndefValue::get(loc_ty)};
    loc_arg = builder_.CreateInsertValue(loc_arg, file_arg, {0U});
    loc_arg = builder_.CreateInsertValue(loc_arg, line_v, {1U});
    loc_arg = builder_.CreateInsertValue(loc_arg, col_v, {2U});
    loc_arg = with_function(loc_arg, loc_ty);

    builder_.CreateCall(handler_fn, {msg_arg, loc_arg})
        ->setCallingConv(handler_fn->getCallingConv());
}

auto llvm_lowering::text_slice(std::string_view text, llvm::Type* slice_ty) -> llvm::Value* {
    auto*        gstr{builder_.CreateGlobalString(std::string{text}, "loc.str")};
    llvm::Value* slice{llvm::UndefValue::get(slice_ty)};
    slice = builder_.CreateInsertValue(slice, gstr, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
    return builder_.CreateInsertValue(
        slice, usize_const(text.size()), {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
}

auto llvm_lowering::source_file_of(stdx::option<const gir::function&> fn) const
    -> std::string_view {
    if (fn && !fn->get_source_file().empty()) { return fn->get_source_file(); }
    const auto root{llvm_module_->getName()};
    return {root.data(), root.size()};
}

auto llvm_lowering::with_function(llvm::Value* location, llvm::StructType* location_ty)
    -> llvm::Value* {
    constexpr u32 FUNCTION_FIELD{3};
    if (location_ty->getNumElements() <= FUNCTION_FIELD) { return location; }
    auto* option_ty{llvm::dyn_cast<llvm::StructType>(location_ty->getElementType(FUNCTION_FIELD))};
    if (!option_ty) { return location; }
    const auto name{lowering_fn_
                        ? stdx::option<std::string_view>{lowering_fn_->get_qualified_name()}
                        : stdx::none};
    return builder_.CreateInsertValue(location, option_text(name, option_ty), {FUNCTION_FIELD});
}

auto llvm_lowering::option_text(stdx::option<std::string_view> text, llvm::StructType* option_ty)
    -> llvm::Constant* {
    // `Option` of a slice keeps its tag in the slice's pointer, where null is `none`
    auto* slice_ty{types_.translate_slice_type()};
    ASSERT(option_ty == slice_ty, "An `Option([:0]u8)` is laid out as its slice");
    if (!text) { return llvm::Constant::getNullValue(slice_ty); }

    // Terminated like the `[:0]u8` it is, which also keeps an exactly 4, 8 or 16 byte name out of
    // Mach-O's 1-aligned `__literal*` sections, where lld reads it with a word load
    auto* data{llvm::ConstantDataArray::getString(context_, *text, true)};
    auto* chars{new llvm::GlobalVariable(
        *llvm_module_, data->getType(), true, llvm::GlobalValue::PrivateLinkage, data, "loc.str")};
    chars->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return llvm::ConstantStruct::get(
        slice_ty, {chars, llvm::ConstantInt::get(types_.get_usize_ty(), text->size())});
}

auto llvm_lowering::emit_lowered_panic(std::string_view message, const gir::instruction& inst)
    -> void {
    PROFILE_FUNCTION();
    auto* panic_fn{llvm_module_->getFunction("panic_handler")};
    if (!panic_fn || panic_fn->getFunctionType()->getNumParams() != 2) {
        auto* trap{
            llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), llvm::Intrinsic::trap)};
        builder_.CreateCall(trap, {});
        return;
    }

    const auto make_slice{[&](std::string_view text, llvm::Type* slice_ty) -> llvm::Value* {
        auto*        gstr{builder_.CreateGlobalString(std::string{text}, "panic.str")};
        llvm::Value* slice{llvm::UndefValue::get(slice_ty)};
        slice =
            builder_.CreateInsertValue(slice, gstr, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
        slice = builder_.CreateInsertValue(
            slice, usize_const(text.size()), {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
        return slice;
    }};

    auto* msg_ty{panic_fn->getFunctionType()->getParamType(0)};
    auto* loc_ty{llvm::cast<llvm::StructType>(panic_fn->getFunctionType()->getParamType(1))};

    const auto   loc{inst.location.value_or(source_location{}).one_based()};
    llvm::Value* loc_arg{llvm::UndefValue::get(loc_ty)};
    loc_arg = builder_.CreateInsertValue(
        loc_arg, make_slice(source_file_of(lowering_fn_), loc_ty->getElementType(0)), {0U});
    loc_arg =
        builder_.CreateInsertValue(loc_arg, builder_.getInt32(static_cast<u32>(loc.line)), {1U});
    loc_arg =
        builder_.CreateInsertValue(loc_arg, builder_.getInt32(static_cast<u32>(loc.column)), {2U});
    loc_arg = with_function(loc_arg, loc_ty);

    builder_.CreateCall(panic_fn, {make_slice(message, msg_ty), loc_arg})
        ->setCallingConv(panic_fn->getCallingConv());
}

auto llvm_lowering::guard_panic_of(llvm::Function& fn) -> stdx::option<guard_panic&> {
    if (const auto found{guard_panics_.find(&fn)}; found != guard_panics_.end()) {
        return found->second;
    }
    auto* panic_fn{llvm_module_->getFunction("panic_handler")};
    if (!panic_fn || panic_fn->getFunctionType()->getNumParams() != 2) { return stdx::none; }

    const llvm::IRBuilderBase::InsertPointGuard keep{builder_};
    auto* block{llvm::BasicBlock::Create(context_, "safety.fail", &fn)};
    builder_.SetInsertPoint(block);
    auto* msg_ty{panic_fn->getFunctionType()->getParamType(0)};
    auto* loc_ty{llvm::cast<llvm::StructType>(panic_fn->getFunctionType()->getParamType(1))};
    auto* message{builder_.CreatePHI(builder_.getPtrTy(), 0, "panic.msg")};
    auto* length{builder_.CreatePHI(usize_const(0)->getType(), 0, "panic.len")};
    auto* line{builder_.CreatePHI(builder_.getInt32Ty(), 0, "panic.line")};
    auto* column{builder_.CreatePHI(builder_.getInt32Ty(), 0, "panic.column")};

    llvm::Value* msg_arg{llvm::UndefValue::get(msg_ty)};
    msg_arg = builder_.CreateInsertValue(
        msg_arg, message, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
    msg_arg =
        builder_.CreateInsertValue(msg_arg, length, {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
    llvm::Value* loc_arg{llvm::UndefValue::get(loc_ty)};
    loc_arg = builder_.CreateInsertValue(
        loc_arg, text_slice(source_file_of(lowering_fn_), loc_ty->getElementType(0)), {0U});
    loc_arg = builder_.CreateInsertValue(loc_arg, line, {1U});
    loc_arg = builder_.CreateInsertValue(loc_arg, column, {2U});
    loc_arg = with_function(loc_arg, loc_ty);
    builder_.CreateCall(panic_fn, {msg_arg, loc_arg})->setCallingConv(panic_fn->getCallingConv());
    builder_.CreateUnreachable();
    return guard_panics_.emplace(&fn, guard_panic{block, message, length, line, column})
        .first->second;
}

auto llvm_lowering::emit_arith_guard(llvm::Value*            bad,
                                     std::string_view        message,
                                     const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    // A vector operation fails when any of its lanes does
    if (bad->getType()->isVectorTy()) { bad = builder_.CreateOrReduce(bad); }
    auto* cur_fn{builder_.GetInsertBlock()->getParent()};
    if (const auto shared{guard_panic_of(*cur_fn)}) {
        auto*      text{builder_.CreateGlobalString(std::string{message}, "panic.str")};
        const auto loc{inst.location.value_or(source_location{}).one_based()};
        auto*      from{builder_.GetInsertBlock()};
        auto*      ok_bb{llvm::BasicBlock::Create(context_, "safety.ok", cur_fn)};
        builder_.CreateCondBr(bad, shared->block, ok_bb);
        shared->message->addIncoming(text, from);
        shared->length->addIncoming(usize_const(message.size()), from);
        shared->line->addIncoming(builder_.getInt32(static_cast<u32>(loc.line)), from);
        shared->column->addIncoming(builder_.getInt32(static_cast<u32>(loc.column)), from);
        builder_.SetInsertPoint(ok_bb);
        return;
    }

    auto* fail_bb{llvm::BasicBlock::Create(context_, "safety.fail", cur_fn)};
    auto* ok_bb{llvm::BasicBlock::Create(context_, "safety.ok", cur_fn)};
    builder_.CreateCondBr(bad, fail_bb, ok_bb);

    builder_.SetInsertPoint(fail_bb);
    emit_lowered_panic(message, inst);
    builder_.CreateUnreachable();

    builder_.SetInsertPoint(ok_bb);
}

auto llvm_lowering::fit_shift_amount(llvm::Value* value, llvm::Value* amount, bool amount_signed)
    -> llvm::Value* {
    auto*      value_ty{value->getType()};
    auto*      amount_ty{amount->getType()};
    const auto width{value_ty->getScalarSizeInBits()};
    if (amount_ty->getScalarSizeInBits() <= width) {
        // A negative amount sign-extends to one no unsigned compare finds in range
        return builder_.CreateIntCast(amount, value_ty, amount_signed, "shamt");
    }
    auto* limit{llvm::ConstantInt::get(amount_ty, width)};
    auto* clamped{builder_.CreateSelect(builder_.CreateICmpUGE(amount, limit), limit, amount)};
    return builder_.CreateTrunc(clamped, value_ty, "shamt");
}

auto llvm_lowering::emit_division_guards(const gir::instruction& inst,
                                         llvm::Value*            lhs,
                                         llvm::Value*            rhs,
                                         bool                    is_signed) -> void {
    auto*      int_ty{lhs->getType()};
    const auto width{int_ty->getScalarSizeInBits()};
    auto*      zero{llvm::ConstantInt::get(int_ty, 0)};
    emit_arith_guard(builder_.CreateICmpEQ(rhs, zero), "integer division by zero", inst);
    if (!is_signed) { return; }
    auto* int_min{llvm::ConstantInt::get(int_ty, llvm::APInt::getSignedMinValue(width))};
    auto* neg_one{llvm::ConstantInt::getSigned(int_ty, -1)};
    auto* edge{builder_.CreateAnd(builder_.CreateICmpEQ(lhs, int_min),
                                  builder_.CreateICmpEQ(rhs, neg_one))};
    emit_arith_guard(edge, "signed division overflow", inst);
}

auto llvm_lowering::emit_checked_arith(const gir::instruction& inst,
                                       llvm::Value*            lhs,
                                       llvm::Value*            rhs,
                                       bool                    is_signed) -> llvm::Value* {
    PROFILE_FUNCTION();
    auto* int_ty{lhs->getType()};
    if (!int_ty->isIntOrIntVectorTy()) { return nullptr; }
    const auto width{int_ty->getScalarSizeInBits()};

    switch (inst.kind) {
    case gir::instruction_kind::ADD:
    case gir::instruction_kind::SUB:
    case gir::instruction_kind::MUL: {
        const auto id{[&] {
            switch (inst.kind) {
            case gir::instruction_kind::ADD:
                return is_signed ? llvm::Intrinsic::sadd_with_overflow
                                 : llvm::Intrinsic::uadd_with_overflow;
            case gir::instruction_kind::SUB:
                return is_signed ? llvm::Intrinsic::ssub_with_overflow
                                 : llvm::Intrinsic::usub_with_overflow;
            default:
                return is_signed ? llvm::Intrinsic::smul_with_overflow
                                 : llvm::Intrinsic::umul_with_overflow;
            }
        }()};
        auto*      fn{llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), id, {int_ty})};
        auto*      pair{builder_.CreateCall(fn, {lhs, rhs})};
        auto*      overflow{builder_.CreateExtractValue(pair, {1U})};

        const std::string_view sign{is_signed ? "signed" : "unsigned"};
        const std::string_view what{inst.kind == gir::instruction_kind::ADD   ? "addition"
                                    : inst.kind == gir::instruction_kind::SUB ? "subtraction"
                                                                              : "multiplication"};
        emit_arith_guard(overflow, fmt::format("{} {} overflow", sign, what), inst);
        return builder_.CreateExtractValue(pair, {0U});
    }
    case gir::instruction_kind::DIV:
    case gir::instruction_kind::MOD:
        emit_division_guards(inst, lhs, rhs, is_signed);
        return nullptr;
    case gir::instruction_kind::SHL:
    case gir::instruction_kind::SHR: {
        auto* limit{llvm::ConstantInt::get(rhs->getType(), width)};
        emit_arith_guard(builder_.CreateICmpUGE(rhs, limit), "shift amount out of range", inst);
        return nullptr;
    }
    default: return nullptr;
    }
}

auto llvm_lowering::emit_float_to_int_guard(const gir::instruction& inst,
                                            llvm::Value*            val,
                                            llvm::Type*             int_ty,
                                            bool                    is_signed) -> void {
    // Truncation fits iff MIN - 1 < val < MAX + 1. The upper bound is a power of two (exact or
    // infinite); the lower one rounds down, which admits no extra float. NaN fails both checks.
    const auto  width{int_ty->getScalarSizeInBits()};
    const auto& semantics{val->getType()->getScalarType()->getFltSemantics()};
    const auto  to_float = [&](const llvm::APInt& bound, llvm::APFloat::roundingMode mode) {
        llvm::APFloat f{semantics};
        DISCARD(f.convertFromAPInt(bound, true, mode));
        return llvm::ConstantFP::get(val->getType(), f);
    };

    const auto min{is_signed ? llvm::APInt::getSignedMinValue(width).sext(width + 2)
                             : llvm::APInt{width + 2, 0}};
    auto*      lo{to_float(min - 1, llvm::APFloat::rmTowardNegative)};
    auto*      hi{to_float(llvm::APInt::getOneBitSet(width + 2, is_signed ? width - 1 : width),
                           llvm::APFloat::rmNearestTiesToEven)};

    auto* in_range{
        builder_.CreateAnd(builder_.CreateFCmpOGT(val, lo), builder_.CreateFCmpOLT(val, hi))};
    emit_arith_guard(
        builder_.CreateNot(in_range), "float value out of range for integer cast", inst);
}

auto llvm_lowering::emit_saturating_arith(const gir::instruction& inst,
                                          llvm::Value*            lhs,
                                          llvm::Value*            rhs,
                                          bool                    is_signed) -> llvm::Value* {
    PROFILE_FUNCTION();
    auto* int_ty{lhs->getType()};
    switch (inst.kind) {
    case gir::instruction_kind::ADD:
        return builder_.CreateBinaryIntrinsic(
            is_signed ? llvm::Intrinsic::sadd_sat : llvm::Intrinsic::uadd_sat, lhs, rhs);
    case gir::instruction_kind::SUB:
        return builder_.CreateBinaryIntrinsic(
            is_signed ? llvm::Intrinsic::ssub_sat : llvm::Intrinsic::usub_sat, lhs, rhs);
    case gir::instruction_kind::MUL: {
        // There's no plain `mul.sat`, but a fixed-point multiply with scale 0 is exactly that
        const auto id{is_signed ? llvm::Intrinsic::smul_fix_sat : llvm::Intrinsic::umul_fix_sat};
        auto*      fn{llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), id, {int_ty})};
        return builder_.CreateCall(fn, {lhs, rhs, builder_.getInt32(0)}, "mulsat");
    }
    case gir::instruction_kind::SHL: {
        // `shl.sat` is poison once the amount reaches the width, where any non-zero lhs saturates
        const auto width{int_ty->getScalarSizeInBits()};
        auto*      zero{llvm::ConstantInt::get(int_ty, 0)};
        auto*      in_range{builder_.CreateICmpULT(rhs, llvm::ConstantInt::get(int_ty, width))};
        auto*      amount{builder_.CreateSelect(in_range, rhs, zero)};
        auto*      shifted{builder_.CreateBinaryIntrinsic(
            is_signed ? llvm::Intrinsic::sshl_sat : llvm::Intrinsic::ushl_sat, lhs, amount)};

        llvm::Value* limit{llvm::ConstantInt::get(int_ty, llvm::APInt::getMaxValue(width))};
        if (is_signed) {
            limit = builder_.CreateSelect(
                builder_.CreateICmpSLT(lhs, zero),
                llvm::ConstantInt::get(int_ty, llvm::APInt::getSignedMinValue(width)),
                llvm::ConstantInt::get(int_ty, llvm::APInt::getSignedMaxValue(width)));
        }
        auto* saturated{builder_.CreateSelect(builder_.CreateICmpEQ(lhs, zero), zero, limit)};
        return builder_.CreateSelect(in_range, shifted, saturated, "shlsat");
    }
    default: UNREACHABLE("Only + - * << have saturating forms");
    }
}

auto llvm_lowering::const_callable(std::string_view           fn_symbol,
                                   stdx::option<types::type&> fn_type,
                                   llvm::Type*                ty) -> llvm::Constant* {
    auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
    if (!st || st->getNumElements() != 2 || !st->getElementType(1)->isPointerTy()) {
        return nullptr;
    }
    const auto fn{fn_type ? fn_type->get_data().as_opt<types::function>() : stdx::none};
    if (!fn || fn->erased) { return nullptr; }
    auto* code_ptr{resolve_named_function(fn_symbol)};
    if (!code_ptr) { return nullptr; }
    return llvm::ConstantStruct::get(st, {code_ptr, get_or_create_fn_trampoline(*fn)});
}

auto llvm_lowering::int_constant_of(ip::index at) const -> stdx::option<i128> {
    if (constants().is_type(at)) { return stdx::none; }
    return int_payload_of(constants().value_at(at));
}

auto llvm_lowering::is_aggregate_constant(ip::index at) const -> bool {
    if (constants().is_type(at)) { return false; }
    const auto& data{constants().value_at(at).data};
    return data.is<ip::aggregate_value>() || data.is<ip::union_value>();
}

auto llvm_lowering::union_payload_bytes(ip::index at, usize size) const -> std::string {
    if (constants().is_type(at)) { return std::string(size, '\0'); } // NOLINT
    return ghoti::codegen::union_payload_bytes(constants().value_at(at), size);
}

auto llvm_lowering::part_address(const ip::address_value& addr, llvm::Type* ty) -> llvm::Constant* {
    auto* gv{llvm::dyn_cast_or_null<llvm::GlobalVariable>(resolve_named_constant(addr.symbol))};
    if (!gv) { return nullptr; }

    // Each step indexes the type it reaches, a struct by its lowered field and an array by element
    auto*                        usize_ty{types_.get_usize_ty()};
    std::vector<llvm::Constant*> indices{llvm::ConstantInt::get(usize_ty, 0)};
    auto*                        at{gv->getValueType()};
    for (const auto step : addr.path) {
        if (auto* st{llvm::dyn_cast<llvm::StructType>(at)}) {
            const auto field{types_.struct_field_index(st, static_cast<u32>(step))};
            indices.emplace_back(llvm::ConstantInt::get(types_.get_int32_ty(), field));
            at = st->getElementType(field);
        } else if (auto* arr{llvm::dyn_cast<llvm::ArrayType>(at)}) {
            indices.emplace_back(llvm::ConstantInt::get(usize_ty, step));
            at = arr->getElementType();
        } else {
            return nullptr;
        }
    }
    auto* first{llvm::ConstantExpr::getInBoundsGetElementPtr(gv->getValueType(), gv, indices)};
    if (!addr.len) { return first; }
    auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
    if (!st || st->getNumElements() != 2) { return nullptr; }
    return llvm::ConstantStruct::get(st, {first, llvm::ConstantInt::get(usize_ty, *addr.len)});
}

auto llvm_lowering::anonymous_pointee(gsl::span<const ip::index> pointee,
                                      const types::type&         type,
                                      llvm::Type*                ty) -> llvm::Constant* {
    const auto slice{type.get_data().as_opt<types::slice>()};
    const auto elem{slice ? stdx::option<types::type&>{slice->underlying}
                          : types::pointee_of(type)};
    if (!elem) { return nullptr; }

    // The pointee is one value, or the elements a slice or `.ptr` reaches
    auto*                        elem_ty{types_.translate(*elem)};
    std::vector<llvm::Constant*> elems;
    for (const auto value : pointee) { elems.emplace_back(const_to_llvm(value, elem_ty)); }
    if (std::ranges::contains(elems, nullptr)) { return nullptr; }
    auto* arr_ty{llvm::ArrayType::get(elem_ty, elems.size())};
    auto* data_gv{new llvm::GlobalVariable{*llvm_module_,
                                           arr_ty,
                                           true,
                                           llvm::GlobalValue::PrivateLinkage,
                                           llvm::ConstantArray::get(arr_ty, elems),
                                           ".ref.data"}};
    data_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    if (ty->isPointerTy()) { return data_gv; }

    auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
    if (!slice || !st || st->getNumElements() != 2) { return nullptr; }
    auto* len{llvm::ConstantInt::get(st->getElementType(1), elems.size())};
    return llvm::ConstantStruct::get(st, {data_gv, len});
}

auto llvm_lowering::const_to_llvm(ip::index at, llvm::Type* ty) -> llvm::Constant* {
    PROFILE_FUNCTION();
    if (!ty) { return nullptr; }
    // A type has no runtime form
    if (constants().is_type(at)) { return llvm::Constant::getNullValue(ty); }
    const auto& constant{constants().value_at(at)};
    const auto& data{constant.data};
    const auto  sema_ty{constant.type};
    if (const auto i{data.as_opt<i64>()}) {
        return int_or_ptr_constant(static_cast<u128>(*i), ty, true);
    }
    if (const auto u{data.as_opt<u64>()}) { return int_or_ptr_constant(*u, ty); }
    if (const auto w{data.as_opt<i128>()}) {
        return int_or_ptr_constant(static_cast<u128>(*w), ty, true);
    }
    if (const auto w{data.as_opt<u128>()}) { return int_or_ptr_constant(*w, ty); }
    if (const auto f{data.as_opt<f128>()}) { return float_constant(*f, ty); }
    if (const auto b{data.as_opt<bool>()}) { return llvm::ConstantInt::getBool(context_, *b); }
    if (const auto e{data.as_opt<ip::enum_value>()}) {
        const auto width{ty->getIntegerBitWidth()};
        return llvm::ConstantInt::get(context_, llvm::APInt(width, e->value.to_words(width)));
    }
    if (const auto s{data.as_opt<std::string>()}) {
        if (auto* callable{const_callable(*s, sema_ty, ty)}) { return callable; }
        if (auto* st{llvm::dyn_cast<llvm::StructType>(ty)}) {
            if (st->getNumElements() == 2 && st->getElementType(0)->isPointerTy() &&
                st->getElementType(1)->isIntegerTy()) {
                const auto slice_data{sema_ty ? sema_ty->get_data().as_opt<types::slice>()
                                              : stdx::none};
                const bool add_nul{slice_data && slice_data->null_terminated};
                auto*      bytes{llvm::ConstantDataArray::getString(context_, *s, add_nul)};
                auto*      data_gv{new llvm::GlobalVariable{*llvm_module_,
                                                            bytes->getType(),
                                                            true,
                                                            llvm::GlobalValue::PrivateLinkage,
                                                            bytes,
                                                            ".str.data"}};
                data_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
                auto* len{llvm::ConstantInt::get(st->getElementType(1), s->size())};
                return llvm::ConstantStruct::get(st, {data_gv, len});
            }
        }
        if (ty->isPointerTy()) {
            if (auto* c{resolve_named_constant(*s)}) { return c; }
            // Pass the module explicitly: `const_to_llvm` also runs while lowering module
            // globals, where the IRBuilder has no insertion block to source it from.
            return builder_.CreateGlobalString(*s, "gstr", 0, llvm_module_.get());
        }
        if (auto* arr_ty{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
            std::string padded{*s};
            padded.resize(static_cast<usize>(arr_ty->getNumElements()), '\0');
            return llvm::ConstantDataArray::getString(context_, padded, false);
        }
        return llvm::Constant::getNullValue(ty);
    }
    if (const auto addr{data.as_opt<ip::address_value>()}) {
        if (!addr->path.empty() || addr->len) {
            if (auto* c{part_address(*addr, ty)}) { return c; }
            return llvm::Constant::getNullValue(ty);
        }
        if (ty->isPointerTy()) {
            if (auto* c{resolve_named_constant(addr->symbol)}) { return c; }
        }
        if (addr->symbol.empty() && !addr->pointee.empty() && sema_ty) {
            if (auto* c{anonymous_pointee(addr->pointee, *sema_ty, ty)}) { return c; }
        }
        return llvm::Constant::getNullValue(ty);
    }
    if (const auto dyn{data.as_opt<ip::dyn_value>()}) {
        auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
        if (!st || st->getNumElements() != 2) { return llvm::Constant::getNullValue(ty); }
        auto* ptr_ty{types_.get_ptr_ty()};
        auto* data_c{dyn->data_symbol.empty() ? llvm::ConstantPointerNull::get(ptr_ty)
                                              : resolve_named_constant(dyn->data_symbol)};
        auto* vt_c{dyn->vtable_symbol.empty() ? llvm::ConstantPointerNull::get(ptr_ty)
                                              : resolve_named_constant(dyn->vtable_symbol)};
        if (!data_c) { data_c = llvm::ConstantPointerNull::get(ptr_ty); }
        if (!vt_c) { vt_c = llvm::ConstantPointerNull::get(ptr_ty); }
        return llvm::ConstantStruct::get(st, {data_c, vt_c});
    }
    if (data.is<ip::nullptr_value>()) { return llvm::Constant::getNullValue(ty); }
    if (const auto un{data.as_opt<ip::union_value>()}) {
        const auto ud{sema_ty ? sema_ty->get_data().as_opt<types::union_t>() : stdx::none};
        if (!ud) { return llvm::Constant::getNullValue(ty); }

        u32 active_idx{0};
        for (usize i{0}; i < ud->fields.size(); ++i) {
            if (ud->field_names[i] == un->active_field) {
                active_idx = static_cast<u32>(i);
                break;
            }
        }

        if (ud->is_bit_packed()) {
            if (!un->payload.empty()) {
                if (const auto int_val{int_constant_of(un->payload.front())}) {
                    return llvm::ConstantInt::get(ty, static_cast<u64>(*int_val));
                }
            }
            return llvm::Constant::getNullValue(ty);
        }

        if (ud->is_untagged) {
            auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
            if (!st || un->payload.empty() || active_idx >= ud->fields.size()) {
                return llvm::Constant::getNullValue(ty);
            }
            const auto payload{un->payload.front()};
            auto*      member_ty{types_.translate(*ud->fields[active_idx])};
            auto*      member{const_to_llvm(payload, member_ty)};
            if (member_ty == st->getElementType(0)) {
                std::vector<llvm::Constant*> elems{member};
                if (st->getNumElements() > 1) {
                    elems.emplace_back(llvm::Constant::getNullValue(st->getElementType(1)));
                }
                return llvm::ConstantStruct::get(st, elems);
            }
            return reinterpret_constant(member, ty, 0, llvm_module_->getDataLayout());
        }

        // A union that keeps its tag in a niche is its payload, or a spare value of the niche
        const auto placed{types_.union_layout_of(*sema_ty)};
        if (const auto filled{placed.tag.as_opt<gir::niche_filled>()}) {
            if (active_idx != filled->data_variant) {
                return with_scalar_at(llvm::Constant::getNullValue(ty),
                                      filled->at.offset,
                                      niche_constant(filled->at, filled->value_of(active_idx)));
            }
            if (un->payload.empty()) { return llvm::Constant::getNullValue(ty); }
            auto* payload_ty{types_.translate(*ud->fields[filled->data_variant])};
            return widened_constant(const_to_llvm(un->payload.front(), payload_ty), ty);
        }

        auto* st{llvm::dyn_cast<llvm::StructType>(ty)};
        if (!st) { return llvm::Constant::getNullValue(ty); }

        auto* tag_c{llvm::ConstantInt::get(st->getElementType(0), active_idx)};
        if (st->getNumElements() == 1) { return llvm::ConstantStruct::get(st, {tag_c}); }

        // An aggregate payload is lowered as its own type and then read back as payload storage
        const auto& dl{llvm_module_->getDataLayout()};
        auto*       payload_ty{st->getElementType(1)};
        if (!un->payload.empty() && active_idx < ud->fields.size() &&
            is_aggregate_constant(un->payload.front())) {
            auto* member{
                const_to_llvm(un->payload.front(), types_.translate(*ud->fields[active_idx]))};
            return llvm::ConstantStruct::get(
                st, {tag_c, reinterpret_constant(member, payload_ty, 0, dl)});
        }

        // A scalar payload is encoded as bytes, which an aligned payload slot reads back as words
        const auto payload_len{static_cast<usize>(dl.getTypeAllocSize(payload_ty).getFixedValue())};
        const auto bytes{un->payload.empty()
                             ? std::string(payload_len, '\0')
                             : union_payload_bytes(un->payload.front(), payload_len)};
        llvm::Constant* payload_c{llvm::ConstantDataArray::getString(context_, bytes, false)};
        if (payload_c->getType() != payload_ty) {
            payload_c = reinterpret_constant(payload_c, payload_ty, 0, dl);
        }
        return llvm::ConstantStruct::get(st, {tag_c, payload_c});
    }
    if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        // A compile-time slice's elements get storage of their own
        if (sema_ty && sema_ty->get_kind() == types::type_kind::SLICE &&
            std::ranges::all_of(agg->elements, [](const auto& e) { return e.has_value(); })) {
            std::vector<ip::index> pointee;
            for (const auto& e : agg->elements) { pointee.emplace_back(*e); }
            if (auto* c{anonymous_pointee(pointee, *sema_ty, ty)}) { return c; }
        }
        // A bit-packed struct is one integer, its fields' bits laid end to end from the lowest
        const auto packed{sema_ty ? sema_ty->get_data().as_opt<types::struct_t>() : stdx::none};
        if (packed && packed->is_bit_packed() && ty->isIntegerTy()) {
            const auto& dl{llvm_module_->getDataLayout()};
            const auto  width{ty->getIntegerBitWidth()};
            const auto  ptr_bits{types_.ptr_bits()};
            llvm::APInt bits{width, 0};
            u32         offset{0};
            for (usize i{0}; i < packed->fields.size(); ++i) {
                const auto field_bits{static_cast<u32>(
                    types::packed_field_bits(*packed->fields[i], ptr_bits).value_or(0))};
                if (field_bits != 0 && i < agg->elements.size() && agg->elements[i]) {
                    auto* field_ty{llvm::IntegerType::get(context_, field_bits)};
                    auto* field{
                        const_to_llvm(*agg->elements[i], types_.translate(*packed->fields[i]))};
                    if (field && field->getType() != field_ty) {
                        field = llvm::ConstantFoldCastOperand(
                            llvm::Instruction::BitCast, field, field_ty, dl);
                    }
                    if (const auto* number{llvm::dyn_cast_if_present<llvm::ConstantInt>(field)}) {
                        bits |= number->getValue().zextOrTrunc(width).shl(offset);
                    }
                }
                offset += field_bits;
            }
            return llvm::ConstantInt::get(ty, bits);
        }

        // A closure's environment lays out its captures like a struct's fields
        const auto field_count{[&] -> stdx::option<usize> {
            if (!sema_ty) { return stdx::none; }
            if (const auto sd{sema_ty->get_data().as_opt<types::struct_t>()}) {
                return sd->fields.size();
            }
            if (const auto cl{sema_ty->get_data().as_opt<types::closure_t>()}) {
                return cl->captures.size();
            }
            return stdx::none;
        }()};
        if (field_count) {
            auto* llvm_st{llvm::dyn_cast<llvm::StructType>(ty)};
            if (!llvm_st) { return llvm::Constant::getNullValue(ty); }
            std::vector<llvm::Constant*> elems;
            elems.reserve(llvm_st->getNumElements());
            for (auto* elem_ty : llvm_st->elements()) {
                elems.emplace_back(llvm::Constant::getNullValue(elem_ty));
            }
            for (usize i{0}; i < *field_count; ++i) {
                const auto elem_idx{types_.struct_field_index(llvm_st, static_cast<u32>(i))};
                if (elem_idx >= elems.size()) { break; }
                if (i < agg->elements.size() && agg->elements[i]) {
                    elems[elem_idx] =
                        const_to_llvm(*agg->elements[i], llvm_st->getElementType(elem_idx));
                }
            }
            return llvm::ConstantStruct::get(llvm_st, elems);
        }
        if (auto* vt{llvm::dyn_cast<llvm::FixedVectorType>(ty)}) {
            std::vector<llvm::Constant*> lanes;
            lanes.reserve(vt->getNumElements());
            for (const auto lane : agg->elements) {
                lanes.emplace_back(const_to_llvm(*lane, vt->getElementType()));
            }
            while (lanes.size() < vt->getNumElements()) {
                lanes.emplace_back(llvm::Constant::getNullValue(vt->getElementType()));
            }
            return llvm::ConstantVector::get(lanes);
        }
        auto* arr_ty{llvm::dyn_cast<llvm::ArrayType>(ty)};
        if (!arr_ty) { return llvm::Constant::getNullValue(ty); }
        auto*                        elem_ty{arr_ty->getElementType()};
        std::vector<llvm::Constant*> elems;
        elems.reserve(static_cast<usize>(arr_ty->getNumElements()));
        for (const auto elem : agg->elements) { elems.emplace_back(const_to_llvm(*elem, elem_ty)); }
        while (elems.size() < arr_ty->getNumElements()) {
            elems.emplace_back(llvm::Constant::getNullValue(elem_ty));
        }
        return llvm::ConstantArray::get(arr_ty, elems);
    }
    return llvm::Constant::getNullValue(ty);
}

auto llvm_lowering::lower_global(const gir::global_decl& g) -> llvm::GlobalVariable* {
    PROFILE_FUNCTION();
    // An `extern` global the module also defines lowers as that definition, whichever comes first
    if (g.linkage == gir::linkage::EXTERN && gir_module_) {
        for (const auto other : gir_module_->get_globals()) {
            if (other->linkage != gir::linkage::EXTERN && other->name == g.name) {
                return lower_global(*other);
            }
        }
    }
    if (const auto it{globals_.find(g.name)}; it != globals_.end()) {
        if (auto* existing{llvm::dyn_cast<llvm::GlobalVariable>(it->second)}) { return existing; }
    }
    if (auto* existing{llvm_module_->getGlobalVariable(g.name)}) { return existing; }
    ensure_reserved_symbols();

    auto* g_type{types_.translate(g.type)};
    // A `void` global has no storage to emit
    if (g_type->isVoidTy() || g_type->isFunctionTy()) { return nullptr; }
    const bool is_const{g.is_constant};
    auto g_linkage{(g.linkage == gir::linkage::INTERNAL) ? llvm::GlobalValue::InternalLinkage
                                                         : llvm::GlobalValue::ExternalLinkage};
    if (g.is_weak && g_linkage != llvm::GlobalValue::InternalLinkage) {
        g_linkage = (g.linkage == gir::linkage::EXTERN) ? llvm::GlobalValue::ExternalWeakLinkage
                                                        : llvm::GlobalValue::WeakAnyLinkage;
    }

    std::string sym_name{g.link_name.empty() ? g.name : g.link_name};
    // A plain (INTERNAL/PUBLIC) ghoti global whose name collides with a C-ABI symbol
    if (g.link_name.empty() && !g.is_weak && g.linkage != gir::linkage::EXPORT &&
        (llvm_module_->getNamedValue(sym_name) || reserved_symbols_.contains(sym_name))) {
        sym_name  = private_symbol_name(sym_name);
        g_linkage = llvm::GlobalValue::InternalLinkage;
    }
    auto* gvar{
        new llvm::GlobalVariable{*llvm_module_, g_type, is_const, g_linkage, nullptr, sym_name}};
    if (g.is_thread_local) {
        gvar->setThreadLocalMode(is_executable_ ? llvm::GlobalValue::LocalExecTLSModel
                                                : llvm::GlobalValue::GeneralDynamicTLSModel);
    }
    if (const auto wanted{types::stricter(g.alignment, types_.explicit_alignment_of(g.type))}) {
        const auto natural{gir::align_of(g.type, types_.target_layout())};
        gvar->setAlignment(llvm::Align{std::max<u64>(natural, types::to_bytes(*wanted))});
    }
    apply_visibility(*gvar, g.visibility);
    globals_[g.name] = gvar;

    llvm::Constant* init{nullptr};
    if (g.const_init) {
        init = const_to_llvm(*g.const_init, g_type);
    } else if (g.init_value && g.init_value->is_literal<std::string>(constants()) &&
               g.type.get_kind() == types::type_kind::SLICE) {
        // The folded value of a comptime str slice is a bare str, but the global's type is a slice
        const auto& bytes{*g.init_value->literal_opt<std::string>(constants())};
        const auto  slice_data{g.type.get_data().as_opt<types::slice>()};
        const bool  add_nul{slice_data && slice_data->null_terminated};
        auto*       data{llvm::ConstantDataArray::getString(context_, bytes, add_nul)};
        auto*       data_gv{new llvm::GlobalVariable{*llvm_module_,
                                                     data->getType(),
                                                     true,
                                                     llvm::GlobalValue::PrivateLinkage,
                                                     data,
                                                     ".str.data"}};
        data_gv->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
        auto* len{llvm::ConstantInt::get(types_.get_usize_ty(), bytes.size())};
        init = llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(g_type), {data_gv, len});
    } else if (g.init_value) {
        if (const auto fn_symbol{g.init_value->literal_opt<std::string>(constants())}) {
            init = const_callable(*fn_symbol, g.init_value->type, g_type);
        }

        // A `dyn` is a pair of symbols, built as a constant struct, and an address is its symbol's
        if (const auto at{g.init_value->data.as_opt<ip::index>()};
            at && !constants().is_type(*at) &&
            (constants().value_at(*at).data.is<ip::dyn_value>() ||
             constants().value_at(*at).data.is<ip::address_value>())) {
            init = const_to_llvm(*at, g_type);
        }
        auto* init_v{init ? nullptr : lower_value(*g.init_value, g.type)};
        if (init_v && llvm::isa<llvm::Constant>(init_v)) {
            init = llvm::cast<llvm::Constant>(init_v);
        }
    }

    if (!init && g.linkage != gir::linkage::EXTERN) { init = llvm::Constant::getNullValue(g_type); }
    if (init) { gvar->setInitializer(init); }

    return gvar;
}

auto llvm_lowering::ensure_reserved_symbols() -> void {
    PROFILE_FUNCTION();
    if (reserved_symbols_built_) { return; }
    reserved_symbols_built_ = true;
    // The synthesized C entry point owns `main` in any linked executable
    if (is_executable_) { reserved_symbols_.emplace("main"); }
    if (!gir_module_) { return; }
    for (const auto f : gir_module_->get_functions()) {
        if (!f->get_link_name().empty()) { reserved_symbols_.emplace(f->get_link_name()); }
    }
    for (const auto g : gir_module_->get_globals()) {
        if (!g->link_name.empty()) { reserved_symbols_.emplace(g->link_name); }
    }
}

auto llvm_lowering::private_symbol_name(std::string_view name) const -> std::string {
    auto candidate{fmt::format("__ghoti.{}", name)};
    for (u32 n{1}; llvm_module_->getNamedValue(candidate) != nullptr; ++n) {
        candidate = fmt::format("__ghoti.{}.{}", name, n);
    }
    return candidate;
}

auto llvm_lowering::declare_function(const gir::function& fn) -> llvm::Function* {
    PROFILE_FUNCTION();
    // A function lowered on its own brings the pool its constants live in
    if (!constants_) { constants_.emplace(fn.constants()); }
    if (const auto it{globals_.find(fn.get_name())}; it != globals_.end()) {
        if (auto* existing{llvm::dyn_cast<llvm::Function>(it->second)}) { return existing; }
    }
    ensure_reserved_symbols();

    const auto fn_data{types::signature_of(fn.get_type())};
    ASSERT(fn_data, "Function must have function sema type");
    auto* fn_ty{types_.translate_function_type(*fn_data)};

    std::string fn_name{fn.get_name()};
    auto        g_linkage{llvm::GlobalValue::ExternalLinkage};
    if (fn.get_linkage() == gir::linkage::INTERNAL) {
        g_linkage = llvm::GlobalValue::InternalLinkage;
    }

    // Whether this function's symbol name is externally meaningful and must be kept verbatim
    bool fixed_symbol{false};
    if (is_executable_ && fn_name == user_main_name_) {
        fn_name      = "_ghoti_main";
        g_linkage    = llvm::GlobalValue::InternalLinkage;
        fixed_symbol = true;
    } else if (!fn.get_link_name().empty()) {
        fn_name      = std::string{fn.get_link_name()};
        fixed_symbol = true;
    }

    if (fn.get_is_weak() && g_linkage != llvm::GlobalValue::InternalLinkage) {
        g_linkage    = (fn.get_linkage() == gir::linkage::EXTERN)
                           ? llvm::GlobalValue::ExternalWeakLinkage
                           : llvm::GlobalValue::WeakAnyLinkage;
        fixed_symbol = true;
    }

    auto* existing{llvm_module_->getFunction(fn_name)};
    if (existing && (fixed_symbol || existing->getFunctionType() == fn_ty)) {
        // Another declaration may bind the same symbol under a different name
        globals_[fn.get_name()] = existing;
        return existing;
    }

    // An internal/pub ghoti definition whose natural name collides with a C-ABI symbol
    if (!fixed_symbol && (existing != nullptr || reserved_symbols_.contains(fn_name))) {
        fn_name   = private_symbol_name(fn_name);
        g_linkage = llvm::GlobalValue::InternalLinkage;
    }

    auto* llvm_fn{llvm::Function::Create(fn_ty, g_linkage, fn_name, llvm_module_.get())};
    llvm_fn->setAttributes(with_reference_attributes(
        with_integer_extensions(llvm_fn->getAttributes(), *fn_data), *fn_data));
    llvm_fn->addFnAttr(llvm::Attribute::NoBuiltin);
    // Non x86-64 Windows links no runtime that could provide a probe symbol
    if (!windows_stack_probe_symbol()) { llvm_fn->addFnAttr("no-stack-arg-probe", "true"); }
    if (fn.get_calling_conv() != ast::calling_convention::C) {
        llvm_fn->setCallingConv(
            to_llvm_callconv(fn.get_calling_conv(), llvm::Triple{llvm_module_->getTargetTriple()}));
    }
    apply_fn_attributes(*llvm_fn, fn.get_attributes());
    for (usize arg_idx{0}; const auto& param : fn.get_params()) {
        auto* p_ty{types_.translate(param->type)};
        if (p_ty->isVoidTy()) { continue; }
        auto* arg{llvm_fn->getArg(static_cast<u32>(arg_idx++))};
        arg->setName(param->name);
    }

    // Every further `@export` name is another symbol for the same code
    for (const auto& alias : fn.get_aliases()) {
        auto* symbol{llvm::GlobalAlias::create(fn_ty,
                                               0,
                                               alias.weak ? llvm::GlobalValue::WeakAnyLinkage
                                                          : llvm::GlobalValue::ExternalLinkage,
                                               alias.name,
                                               llvm_fn,
                                               llvm_module_.get())};
        apply_visibility(*symbol, alias.visibility);
    }

    if (fn.get_attributes().testing) { llvm_fn->addFnAttr(TESTING_FN_ATTRIBUTE); }

    globals_[fn.get_name()] = llvm_fn;
    return llvm_fn;
}

auto llvm_lowering::lower_function(const gir::function& fn) -> llvm::Function* {
    PROFILE_FUNCTION();
    auto* llvm_fn{declare_function(fn)};
    if (!llvm_fn) { return llvm_fn; }
    const auto fn_data{types::signature_of(fn.get_type())};
    if (fn.get_linkage() == gir::linkage::EXTERN || fn.get_segments().empty() ||
        (fn_data && is_comptime_only_signature(*fn_data))) {
        return llvm_fn;
    }
    clear_locals();
    lowering_fn_.emplace(fn);
    lexical_blocks_.assign(fn.get_blocks().size(), nullptr);

    // Pre-allocate basic blocks for all segments
    for (const auto seg : fn.get_segments()) {
        auto* bb{llvm::BasicBlock::Create(
            context_, fmt::format("seg_{}", std::to_underlying(seg->get_id())), llvm_fn)};
        segment_blocks_[seg->get_id()] = bb;
    }

    // What has no location of its own is placed at the declaration until an instruction says
    if (debug_) {
        scope_.emplace(debug_->define_function(*llvm_fn, fn));
        builder_.SetCurrentDebugLocation(debug_->declaration(*scope_));
    }

    // Bind parameters; spilled slots (if any) go at the top of the entry block
    builder_.SetInsertPoint(segment_blocks_[fn.get_segments()[0]->get_id()]);
    for (usize arg_idx{0}; const auto& param : fn.get_params()) {
        auto* p_ty{types_.translate(param->type)};
        if (p_ty->isVoidTy()) {
            // Void params have no LLVM argument but are still referenced like void loads
            set_local(param->id, nullptr);
            continue;
        }
        auto* arg{llvm_fn->getArg(static_cast<u32>(arg_idx++))};
        if (param->type.get_kind() == types::type_kind::SLICE) {
            // Slices need to be addressable for runtime-indexed element access so spill the
            // incoming by-value slice to the stack.
            auto* slot{builder_.CreateAlloca(p_ty, nullptr, "param_slot")};
            builder_.CreateStore(arg, slot);
            set_local(param->id, slot);
        } else {
            set_local(param->id, arg);
        }
    }

    // The result slot is a slot of the result type, which the ABI passes may make the `sret`
    if (const auto slot{fn.get_result_slot()}; slot && fn_data) {
        auto* result_ty{types_.translate(fn_data->return_type)};
        auto* result{builder_.CreateAlloca(result_ty, nullptr, "result")};
        placed_.results.insert(result);
        set_local(*slot, result);
        // A local returned in place is found in the result slot
        describe_variable(*slot);
    }

    // Each named parameter, numbered from 1 as the signature is written
    if (scope_) {
        for (u32 arg{0}; const auto& param : fn.get_params()) {
            ++arg;
            auto* held{get_local_opt(param->id).value_or(nullptr)};
            if (held == nullptr || param->name.empty() || param->name == "_") { continue; }
            const gir::function::variable var{.name       = param->name,
                                              .type       = param->type,
                                              .line       = fn.get_line(),
                                              .column     = fn.get_column(),
                                              .is_address = llvm::isa<llvm::AllocaInst>(held)};
            debug_->describe_variable(*scope_, var, *held, arg, *builder_.GetInsertBlock());
        }
    }

    if (fn.get_is_test()) {
        builder_.CreateStore(builder_.getInt1(false), get_or_create_test_failed_flag());
        builder_.CreateStore(builder_.getInt1(false), get_or_create_test_skipped_flag());
        builder_.CreateStore(builder_.getInt1(false), get_or_create_test_abort_flag());
    }

    // Lower each segment; dead code after a diverging expression was never type checked
    const auto reachable{fn.reachable_segments()};
    for (const auto seg : fn.get_segments()) {
        auto* bb{segment_blocks_[seg->get_id()]};
        builder_.SetInsertPoint(bb);
        if (const auto idx{std::to_underlying(seg->get_id())};
            idx < reachable.size() && !reachable[idx]) {
            builder_.CreateUnreachable();
            continue;
        }

        // A known variable is described between the instructions its binding came between
        const auto instructions{seg->get_instructions()};
        for (usize at{0}; at < instructions.size(); ++at) {
            describe_constants(seg->get_id(), at);
            lower_instruction(*instructions[at]);
        }
        describe_constants(seg->get_id(), instructions.size());
        if (!bb->hasTerminator()) {
            gsl::not_null<const types::type*> target_ret{&fn.get_type()};
            if (const auto ref{target_ret->get_data().as_opt<types::reference>()}) {
                target_ret = &ref->underlying;
            }
            if (const auto ptr{target_ret->get_data().as_opt<types::pointer>()}) {
                target_ret = &ptr->underlying;
            }
            const auto fn_ret_data{target_ret->get_data().as_opt<types::function>()};
            if (fn_ret_data && fn_ret_data->return_type.get_kind() == types::type_kind::VOID_) {
                builder_.CreateRetVoid();
            } else {
                builder_.CreateUnreachable();
            }
        }
    }

    if (fn.get_is_test()) {
        auto*                          flag{get_or_create_test_failed_flag()};
        std::vector<llvm::ReturnInst*> rets;
        for (auto& bb : *llvm_fn) {
            if (auto* ret{llvm::dyn_cast<llvm::ReturnInst>(bb.getTerminator())}) {
                if (auto* rv{ret->getReturnValue()}; rv && rv->getType()->isIntegerTy(1)) {
                    rets.emplace_back(ret);
                }
            }
        }
        for (auto* ret : rets) {
            llvm::IRBuilder<> rb{ret};
            auto*             failed{rb.CreateLoad(rb.getInt1Ty(), flag, "test.failed")};
            auto*             combined{
                rb.CreateAnd(ret->getReturnValue(), rb.CreateNot(failed), "test.result")};
            rb.CreateRet(combined);
            ret->eraseFromParent();
        }
    }

    // A whole aggregate loaded for nothing, as a value only sliced is, does nothing
    std::vector<llvm::LoadInst*> dead_loads;
    for (auto& bb : *llvm_fn) {
        for (auto& inst : bb) {
            if (auto* load{llvm::dyn_cast<llvm::LoadInst>(&inst)};
                load && load->use_empty() && !load->isVolatile() &&
                load->getType()->isAggregateType()) {
                dead_loads.emplace_back(load);
            }
        }
    }
    for (auto* load : dead_loads) { load->eraseFromParent(); }

    scope_.reset();
    builder_.SetCurrentDebugLocation(llvm::DebugLoc{});
    return llvm_fn;
}

auto llvm_lowering::lower_value(const gir::value&                val,
                                stdx::option<const types::type&> expected_type) -> llvm::Value* {
    PROFILE_FUNCTION();
    return val.data.visit(
        [this](gir::local_id loc) -> llvm::Value* {
            const auto it{locals_.find(loc)};
            ASSERT(it != locals_.end(), "Referenced GIR local was never lowered");
            return it->second;
        },
        [this, &val, expected_type](ip::index at) -> llvm::Value* {
            return lower_constant(val, at, expected_type);
        });
}

auto llvm_lowering::lower_string(const std::string&               str,
                                 stdx::option<const types::type&> value_type,
                                 stdx::option<const types::type&> expected_type) -> llvm::Value* {
    auto ty{expected_type};
    if (!ty && value_type) { ty = value_type; }
    // A fn-typed string value names a function rather than holding string data
    if (value_type && value_type->get_kind() == types::type_kind::FUNCTION) {
        ty = value_type;
    } else if (const auto p{ty ? ty->get_data().as_opt<types::pointer>() : stdx::none};
               p && p->underlying.get_kind() == types::type_kind::FUNCTION) {
        ty = p->underlying;
    }
    if (ty && ty->get_kind() == types::type_kind::FUNCTION) {
        if (auto* fn{resolve_named_function(str)}) { return fn; }
        // Not yet declared in this translation unit for the linker to resolve
        const auto fn_data{ty->get_data().as_opt<types::function>()};
        ASSERT(fn_data, "FUNCTION-typed value must carry function type data");
        auto* fn_ty{types_.translate_function_type(*fn_data)};
        return llvm::Function::Create(
            fn_ty, llvm::Function::ExternalLinkage, str, llvm_module_.get());
    }
    if (ty && ty->get_kind() == types::type_kind::ARRAY) {
        return llvm::ConstantDataArray::getString(context_, str, true);
    }
    // Give `CreateGlobalString` the module directly
    return builder_.CreateGlobalString(str, "str", 0, llvm_module_.get());
}

auto llvm_lowering::lower_constant(const gir::value&                val,
                                   ip::index                        at,
                                   stdx::option<const types::type&> expected_type) -> llvm::Value* {
    // A type has no runtime form
    if (constants().is_type(at)) { return nullptr; }
    return constants().value_at(at).data.visit(
        [this, &val, expected_type](i64 i) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type    ? (val.type->get_kind() == types::type_kind::COMPTIME_INT &&
                                              (i < std::numeric_limits<i32>::min() ||
                                               i > std::numeric_limits<i32>::max())
                                          ? types_.get_int64_ty()
                                          : types_.translate(*val.type))
                                   : types_.get_int64_ty()};
            return int_or_ptr_constant(static_cast<u128>(i), ty, true);
        },
        [this, &val, expected_type](u64 u) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type    ? (val.type->get_kind() == types::type_kind::COMPTIME_INT &&
                                              u > std::numeric_limits<u32>::max()
                                          ? types_.get_int64_ty()
                                          : types_.translate(*val.type))
                                   : types_.get_int64_ty()};
            return int_or_ptr_constant(u, ty);
        },
        [this, &val, expected_type](i128 w) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type
                         ? (val.type->get_kind() == types::type_kind::COMPTIME_INT &&
                                    (w < static_cast<i128>(std::numeric_limits<i32>::min()) ||
                                     w > static_cast<i128>(std::numeric_limits<i32>::max()))
                                ? (w < static_cast<i128>(std::numeric_limits<i64>::min()) ||
                                           w > static_cast<i128>(std::numeric_limits<i64>::max())
                                       ? llvm::Type::getInt128Ty(context_)
                                       : types_.get_int64_ty())
                                : types_.translate(*val.type))
                         : types_.get_int64_ty()};
            return int_or_ptr_constant(static_cast<u128>(w), ty, true);
        },
        [this, &val, expected_type](u128 w) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type    ? (val.type->get_kind() == types::type_kind::COMPTIME_INT &&
                                              w > std::numeric_limits<u32>::max()
                                          ? (w > std::numeric_limits<u64>::max()
                                                 ? llvm::Type::getInt128Ty(context_)
                                                 : types_.get_int64_ty())
                                          : types_.translate(*val.type))
                                   : types_.get_int64_ty()};
            return int_or_ptr_constant(w, ty);
        },
        [this, &val, expected_type](const big_int& b) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type    ? types_.translate(*val.type)
                                   : nullptr};
            if (!ty || !ty->isIntegerTy()) {
                ty = llvm::IntegerType::get(context_, static_cast<u32>(b.signed_bits()));
            }
            const auto width{ty->getIntegerBitWidth()};
            const auto words{b.to_words(width)};
            return llvm::ConstantInt::get(context_, llvm::APInt(width, words));
        },
        [this, &val, expected_type](f128 f) -> llvm::Value* {
            auto* ty{expected_type ? types_.translate(*expected_type)
                     : val.type    ? types_.translate(*val.type)
                                   : types_.get_double_ty()};
            return float_constant(f, ty);
        },
        [this](bool b) -> llvm::Value* { return llvm::ConstantInt::getBool(context_, b); },
        [this, &val, expected_type](const std::string& str) -> llvm::Value* {
            return lower_string(str, val.type, expected_type);
        },
        [this, &val, expected_type](gir::undefined_val) -> llvm::Value* {
            // A bare `undefined` may still carry the placeholder UNDEFINED/POISON type; fall back
            // to the expected type.
            const auto usable{[](stdx::option<const types::type&> t) {
                return t && !t->is_poison() && t->get_kind() != types::type_kind::UNDEFINED;
            }};
            const auto ty{usable(val.type)        ? val.type
                          : usable(expected_type) ? expected_type
                                                  : stdx::none};
            auto*      llty{ty ? types_.translate(*ty) : types_.get_int64_ty()};
            if (llty->isVoidTy()) { return nullptr; }
            return llvm::UndefValue::get(llty);
        },
        [this, &val, expected_type](gir::zero_val) -> llvm::Value* {
            const auto ty{expected_type ? stdx::option<const types::type&>{expected_type}
                                        : val.type};
            auto*      llty{ty ? types_.translate(*ty) : types_.get_int64_ty()};
            if (llty->isVoidTy()) { return nullptr; }
            return llvm::Constant::getNullValue(llty);
        },
        [](gir::void_val) -> llvm::Value* { return nullptr; },
        [this](gir::nullptr_val) -> llvm::Value* {
            return llvm::ConstantPointerNull::get(types_.get_ptr_ty());
        },
        [](ip::no_type_value) -> llvm::Value* { return nullptr; },
        [](const auto&) -> llvm::Value* {
            UNREACHABLE(
                "An aggregate, enum, union, address, or poison constant is never an operand");
        });
}

auto llvm_lowering::lower_instruction(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    // An instruction with no location of its own is on line 0, which a debugger steps past
    if (scope_) {
        builder_.SetCurrentDebugLocation(debug_->location(debug_scope(inst.scope), inst.location));
    }
    llvm::Value* result_val{nullptr};

    switch (inst.kind) {
    case gir::instruction_kind::ALLOCA:            result_val = emit_alloca(inst); break;
    case gir::instruction_kind::LOAD:              result_val = emit_load(inst); break;
    case gir::instruction_kind::STORE:             emit_store(inst); return;
    case gir::instruction_kind::GET_ELEMENT_PTR:   result_val = emit_get_element_ptr(inst); break;
    case gir::instruction_kind::UNION_TAG:         result_val = emit_union_tag(inst); break;
    case gir::instruction_kind::SET_UNION_TAG:     emit_set_union_tag(inst); return;
    case gir::instruction_kind::UNION_PAYLOAD_PTR: result_val = emit_union_payload_ptr(inst); break;
    case gir::instruction_kind::ADDRESS_OF:        result_val = emit_address_of(inst); break;
    case gir::instruction_kind::DEREF:             result_val = emit_deref(inst); break;
    case gir::instruction_kind::GLOBAL_ADDR:       result_val = emit_global_addr(inst); break;
    case gir::instruction_kind::CONSTANT:          result_val = emit_const(inst); break;
    case gir::instruction_kind::ADD:
    case gir::instruction_kind::SUB:
    case gir::instruction_kind::MUL:
    case gir::instruction_kind::DIV:
    case gir::instruction_kind::MOD:
    case gir::instruction_kind::AND:
    case gir::instruction_kind::OR:
    case gir::instruction_kind::XOR:
    case gir::instruction_kind::SHL:
    case gir::instruction_kind::SHR:               result_val = emit_binary(inst); break;
    case gir::instruction_kind::NEG:
    case gir::instruction_kind::NOT:
    case gir::instruction_kind::BITNOT:            result_val = emit_unary(inst); break;
    case gir::instruction_kind::EQ:
    case gir::instruction_kind::NE:
    case gir::instruction_kind::LT:
    case gir::instruction_kind::LE:
    case gir::instruction_kind::GT:
    case gir::instruction_kind::GE:                result_val = emit_comparison(inst); break;
    case gir::instruction_kind::WIDEN_CAST:
    case gir::instruction_kind::INT_CAST:
    case gir::instruction_kind::TRUNC_CAST:
    case gir::instruction_kind::BIT_CAST:
    case gir::instruction_kind::PTR_CAST:
    case gir::instruction_kind::INT_FROM_PTR:
    case gir::instruction_kind::PTR_FROM_INT:      result_val = emit_cast(inst); break;
    case gir::instruction_kind::MAKE_CALLABLE:     result_val = emit_make_callable(inst); break;
    case gir::instruction_kind::SPLAT:
    case gir::instruction_kind::EXTRACT_LANE:
    case gir::instruction_kind::INSERT_LANE:
    case gir::instruction_kind::REPACK:
    case gir::instruction_kind::SHUFFLE:
    case gir::instruction_kind::SELECT:
    case gir::instruction_kind::LOOKUP:
    case gir::instruction_kind::REDUCE:            result_val = emit_vector_op(inst); break;
    case gir::instruction_kind::CALL:              {
        auto*              block{builder_.GetInsertBlock()};
        llvm::Instruction* before{block && !block->empty() ? &block->back() : nullptr};
        result_val = emit_call(inst);
        if (inst.destination) { place_call_result(inst, result_val); }
        if (inst.call_modifier && block) {
            apply_call_modifier(*inst.call_modifier, *block, before);
        }
        break;
    }
    case gir::instruction_kind::BUILTIN_CALL: result_val = emit_builtin_call(inst); break;
    case gir::instruction_kind::INLINE_ASM:   result_val = emit_inline_asm(inst); break;
    case gir::instruction_kind::RET:          emit_ret(inst); return;
    case gir::instruction_kind::GOTO:         emit_goto(inst); return;
    case gir::instruction_kind::COND_GOTO:    emit_cond_goto(inst); return;
    case gir::instruction_kind::UNREACHABLE:  emit_unreachable(); return;
    case gir::instruction_kind::SUSPEND:      UNREACHABLE("`split` rewrites every suspend");
    }

    if (result_val && inst.result) { set_local(*inst.result, result_val); }
    if (inst.result) { describe_variable(*inst.result); }
}

auto llvm_lowering::describe_variable(gir::local_id id) -> void {
    if (!scope_ || !lowering_fn_) { return; }
    const auto var{lowering_fn_->variable_of(id)};
    auto*      place{var ? get_local_opt(id).value_or(nullptr) : nullptr};
    auto*      block{builder_.GetInsertBlock()};
    if (place == nullptr || block->hasTerminator()) { return; }
    debug_->describe_variable(debug_scope(var->scope), *var, *place, 0, *block);
}

auto llvm_lowering::describe_constants(gir::segment_id segment, usize after) -> void {
    if (!scope_ || !lowering_fn_) { return; }
    auto* block{builder_.GetInsertBlock()};
    if (block->hasTerminator()) { return; }
    for (const auto& known : lowering_fn_->get_constant_variables()) {
        if (known.segment != segment || known.after != after) { continue; }
        if (auto* value{const_to_llvm(known.value, types_.translate(known.var.type))}) {
            debug_->describe_variable(debug_scope(known.var.scope), known.var, *value, 0, *block);
        }
    }
}

auto llvm_lowering::debug_scope(stdx::option<u32> block) -> llvm::DILocalScope& {
    if (!block) { return *scope_; }
    auto*& made{lexical_blocks_[*block]};
    if (made == nullptr) {
        const auto& lexical{lowering_fn_->get_blocks()[*block]};
        auto&       parent{debug_scope(lexical.parent)};
        made = &debug_->lexical_block(parent, lexical.line, lexical.column);
    }
    return *made;
}

auto llvm_lowering::emit_alloca(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.type, "Alloca requires a type");
    auto* elem_ty{types_.translate(*inst.type)};
    if (elem_ty->isVoidTy()) {
        auto* dummy{llvm::UndefValue::get(types_.get_ptr_ty())};
        if (inst.result) { set_local(*inst.result, dummy); }
        return dummy;
    }

    // Every slot lives in the entry block: one placed where a loop body declares it would take
    // fresh stack on each iteration
    auto&             entry{builder_.GetInsertBlock()->getParent()->getEntryBlock()};
    llvm::IRBuilder<> entry_builder{&entry, entry.getFirstInsertionPt()};
    auto*             slot{entry_builder.CreateAlloca(elem_ty, nullptr, "slot")};
    const auto wanted{types::stricter(inst.alignment, types_.explicit_alignment_of(*inst.type))};
    if (wanted && types::to_bytes(*wanted) > slot->getAlign().value()) {
        slot->setAlignment(llvm::Align{types::to_bytes(*wanted)});
    }
    if (inst.result) { set_local(*inst.result, slot); }
    return slot;
}

auto llvm_lowering::emit_load(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "Load requires a pointer operand");
    ASSERT(inst.type, "Load requires a target type");
    auto* elem_ty{types_.translate(*inst.type)};
    if (elem_ty->isVoidTy()) {
        if (inst.result) { set_local(*inst.result, nullptr); }
        return nullptr;
    }

    auto* ptr{lower_value(inst.operands[0])};
    if (!ptr) {
        if (inst.result) { set_local(*inst.result, nullptr); }
        return nullptr;
    }

    if (!ptr->getType()->isPointerTy()) {
        if (inst.result) { set_local(*inst.result, ptr); }
        return ptr;
    }

    auto* loaded{builder_.CreateLoad(elem_ty, ptr, inst.is_volatile(), "loadtmp")};
    if (inst.align) { loaded->setAlignment(llvm::Align{types::to_bytes(*inst.align)}); }
    // A reference is never null, and an enum or an excluding field holds only its own values
    if (inst.type->get_kind() == types::type_kind::REFERENCE && elem_ty->isPointerTy()) {
        loaded->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(context_, {}));
    }
    if (const auto range{inst.valid ? constant_range(*inst.valid) : enum_range(*inst.type)};
        range && elem_ty->isIntegerTy(range->getBitWidth())) {
        loaded->setMetadata(
            llvm::LLVMContext::MD_range,
            llvm::MDBuilder{context_}.createRange(range->getLower(), range->getUpper()));
        loaded->setMetadata(llvm::LLVMContext::MD_noundef, llvm::MDNode::get(context_, {}));
    }
    if (inst.result) { set_local(*inst.result, loaded); }
    return loaded;
}

auto llvm_lowering::emit_store(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    // Either `store val, dest` or a result slot initialized from its single operand
    const bool has_explicit_dest{inst.operands.size() >= 2};
    if (!has_explicit_dest && (!inst.result || inst.operands.empty())) { return; }

    auto*       dest_ptr{has_explicit_dest ? lower_value(inst.operands[0])
                                           : lower_value(gir::value{*inst.result})};
    const auto& source{inst.operands[has_explicit_dest ? 1 : 0]};
    auto*       val{lower_value(source, inst.type)};
    if (!dest_ptr || !dest_ptr->getType()->isPointerTy() || !val || val->getType()->isVoidTy()) {
        return;
    }
    // A by-value aggregate held at an address, as a spilled slice parameter, is stored by its bytes
    val = load_aggregate_arg(source, val);
    auto* stored{builder_.CreateStore(val, dest_ptr, inst.is_volatile())};
    if (inst.align) { stored->setAlignment(llvm::Align{types::to_bytes(*inst.align)}); }
}

auto llvm_lowering::emit_get_element_ptr(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.operands.size() >= 2, "GEP requires base and at least one index");
    // A void element has no storage (e.g. the payload of an all-void union), so there is no field
    if (inst.type && types_.translate(*inst.type)->isVoidTy()) {
        auto* dummy{llvm::UndefValue::get(types_.get_ptr_ty())};
        if (inst.result) { set_local(*inst.result, dummy); }
        return dummy;
    }

    auto* base_ptr{lower_value(inst.operands[0])};
    ASSERT(base_ptr, "GEP base pointer must be non-null");

    if (!base_ptr->getType()->isPointerTy()) {
        std::vector<u32> extract_indices;
        for (const auto& operand : inst.operands | std::views::drop(1)) {
            auto* idx{lower_value(operand)};
            if (auto* ci{llvm::dyn_cast_or_null<llvm::ConstantInt>(idx)}) {
                extract_indices.emplace_back(static_cast<u32>(ci->getZExtValue()));
            }
        }
        if (!extract_indices.empty() && inst.operands[0].type &&
            (inst.operands[0].type->get_kind() == types::type_kind::STRUCT ||
             inst.operands[0].type->get_kind() == types::type_kind::CLOSURE)) {
            extract_indices.front() =
                types_.struct_field_index(base_ptr->getType(), extract_indices.front());
        }
        auto* extracted{builder_.CreateExtractValue(base_ptr, extract_indices, "extval")};
        if (inst.result) { set_local(*inst.result, extracted); }
        return extracted;
    }

    llvm::Type*               source_elem_ty{nullptr};
    std::vector<llvm::Value*> indices;

    if (inst.operands[0].type) {
        const auto& base_type{*inst.operands[0].type};
        switch (base_type.get_kind()) {
        case types::type_kind::STRUCT:
        case types::type_kind::UNION:
        case types::type_kind::CLOSURE:
            source_elem_ty = types_.translate(base_type);
            indices.emplace_back(builder_.getInt32(0));
            for (const auto& operand : inst.operands | std::views::drop(1)) {
                auto* idx{lower_value(operand)};
                if (idx && idx->getType()->isIntegerTy(64)) {
                    idx = builder_.CreateIntCast(idx, types_.get_int32_ty(), false);
                }
                const bool is_field_index{indices.size() == 1 &&
                                          base_type.get_kind() != types::type_kind::UNION};
                if (auto* ci{llvm::dyn_cast_or_null<llvm::ConstantInt>(idx)};
                    ci && is_field_index) {
                    const auto field{static_cast<u32>(ci->getZExtValue())};
                    idx = builder_.getInt32(types_.struct_field_index(source_elem_ty, field));
                }
                indices.emplace_back(idx);
            }
            break;
        case types::type_kind::ARRAY:
            source_elem_ty = types_.translate(base_type);
            indices.emplace_back(builder_.getInt64(0));
            for (const auto& operand : inst.operands | std::views::drop(1)) {
                indices.emplace_back(lower_value(operand));
            }
            break;
        case types::type_kind::SLICE:
        case types::type_kind::DYN:
            source_elem_ty = base_type.get_kind() == types::type_kind::DYN
                                 ? static_cast<llvm::Type*>(types_.translate_dyn_fat_ptr())
                                 : types_.translate_slice_type();
            indices.emplace_back(builder_.getInt32(0));
            for (const auto& operand : inst.operands | std::views::drop(1)) {
                auto* idx{lower_value(operand)};
                if (idx && idx->getType()->isIntegerTy(64)) {
                    idx = builder_.CreateIntCast(idx, types_.get_int32_ty(), false);
                }
                indices.emplace_back(idx);
            }
            break;
        case types::type_kind::POINTER: {
            if (const auto ptr_data{base_type.get_data().as_opt<types::pointer>()}) {
                source_elem_ty = types_.translate(ptr_data->underlying);
            } else {
                source_elem_ty = types_.get_int8_ty();
            }

            for (const auto& operand : inst.operands | std::views::drop(1)) {
                indices.emplace_back(lower_value(operand));
            }
            break;
        }
        case types::type_kind::REFERENCE: {
            if (const auto ref_data{base_type.get_data().as_opt<types::reference>()}) {
                source_elem_ty = types_.translate(ref_data->underlying);
            } else {
                source_elem_ty = types_.get_int8_ty();
            }

            for (const auto& operand : inst.operands | std::views::drop(1)) {
                indices.emplace_back(lower_value(operand));
            }
            break;
        }
        default:
            if (inst.type) {
                source_elem_ty = types_.translate(*inst.type);
            } else {
                source_elem_ty = types_.get_int8_ty();
            }

            for (const auto& operand : inst.operands | std::views::drop(1)) {
                indices.emplace_back(lower_value(operand));
            }
            break;
        }
    } else if (inst.type) {
        source_elem_ty = types_.translate(*inst.type);
        for (const auto& operand : inst.operands | std::views::drop(1)) {
            indices.emplace_back(lower_value(operand));
        }
    } else {
        source_elem_ty = types_.get_int8_ty();
        for (const auto& operand : inst.operands | std::views::drop(1)) {
            indices.emplace_back(lower_value(operand));
        }
    }

    // Zero-sized elements, as a `[N]void`'s, all sit at the base address
    if (source_elem_ty->isVoidTy()) {
        if (inst.result) { set_local(*inst.result, base_ptr); }
        return base_ptr;
    }

    auto* gep{builder_.CreateInBoundsGEP(source_elem_ty, base_ptr, indices, "geptmp")};
    if (inst.result) { set_local(*inst.result, gep); }
    return gep;
}

auto llvm_lowering::union_address(const gir::instruction& inst) -> llvm::Value* {
    ASSERT(!inst.operands.empty() && inst.operands[0].type, "A union instruction needs a union");
    auto* at{lower_value(inst.operands[0])};
    ASSERT(at, "A union instruction's address must be non-null");
    if (at->getType()->isPointerTy()) { return at; }

    auto&             entry{builder_.GetInsertBlock()->getParent()->getEntryBlock()};
    llvm::IRBuilder<> entry_builder{&entry, entry.getFirstInsertionPt()};
    auto*             slot{entry_builder.CreateAlloca(at->getType(), nullptr, "union.slot")};
    builder_.CreateStore(at, slot);
    return slot;
}

auto llvm_lowering::niche_type(const gir::niche& at) -> llvm::Type* {
    if (at.is_pointer) { return types_.get_ptr_ty(); }
    return llvm::IntegerType::get(context_, at.valid.bits);
}

auto llvm_lowering::niche_constant(const gir::niche& at, u128 value) -> llvm::Constant* {
    const std::array<u64, 2> words{static_cast<u64>(value), static_cast<u64>(value >> 64)};
    if (!at.is_pointer) {
        return llvm::ConstantInt::get(context_, llvm::APInt{at.valid.bits, words});
    }
    if (value == 0) { return llvm::ConstantPointerNull::get(types_.get_ptr_ty()); }
    return llvm::ConstantExpr::getIntToPtr(
        llvm::ConstantInt::get(types_.get_usize_ty(), words.front()), types_.get_ptr_ty());
}

auto llvm_lowering::niche_address(llvm::Value* address, const gir::niche& at) -> llvm::Value* {
    if (at.offset == 0) { return address; }
    return builder_.CreateConstInBoundsGEP1_64(types_.get_int8_ty(), address, at.offset, "niche");
}

auto llvm_lowering::emit_niche_tag(const gir::instruction&  inst,
                                   const gir::niche_filled& filled,
                                   llvm::IntegerType*       tag_ty) -> llvm::Value* {
    const auto& un{inst.operands[0].type->get_data().as<types::union_t>()};
    const auto  others{un.fields.size() - 1};
    auto*       data{llvm::ConstantInt::get(tag_ty, filled.data_variant)};
    if (others == 0) { return data; }

    auto* held{builder_.CreateLoad(
        niche_type(filled.at), niche_address(union_address(inst), filled.at), "niche.val")};
    // With one other variant the tag is a single compare
    if (others == 1) {
        const auto other{filled.data_variant == 0 ? usize{1} : usize{0}};
        auto*      is_other{
            builder_.CreateICmpEQ(held, niche_constant(filled.at, filled.value_of(other)))};
        return builder_.CreateSelect(is_other, llvm::ConstantInt::get(tag_ty, other), data, "tag");
    }

    // The spare values count up from the first, one per variant, skipping the data variant
    auto* int_ty{llvm::IntegerType::get(context_, filled.at.valid.bits)};
    auto* bits{filled.at.is_pointer ? builder_.CreatePtrToInt(held, int_ty) : held};
    auto* first{niche_constant({.offset = 0, .valid = filled.at.valid, .is_pointer = false},
                               filled.at.valid.spare_at(0))};
    auto* nth{builder_.CreateSub(bits, first, "niche.nth")};
    auto* is_other{builder_.CreateICmpULT(nth, llvm::ConstantInt::get(int_ty, others))};
    auto* index{builder_.CreateIntCast(nth, tag_ty, false)};
    auto* past_data{builder_.CreateICmpUGE(index, data)};
    auto* variant{builder_.CreateAdd(index, builder_.CreateZExt(past_data, tag_ty))};
    return builder_.CreateSelect(is_other, variant, data, "tag");
}

auto llvm_lowering::emit_union_tag(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.type, "A union's tag is read as an integer type");
    auto&      union_type{*inst.operands[0].type};
    auto*      tag_ty{llvm::cast<llvm::IntegerType>(types_.translate(*inst.type))};
    const auto layout{types_.union_layout_of(union_type)};
    auto*      tag{layout.tag.visit(
        [&](const gir::niche_filled& filled) -> llvm::Value* {
            return emit_niche_tag(inst, filled, tag_ty);
        },
        [&](const gir::separate_tag&) -> llvm::Value* {
            auto* union_ty{llvm::cast<llvm::StructType>(types_.translate(union_type))};
            auto* tag_at{builder_.CreateStructGEP(union_ty, union_address(inst), 0, "tag.ptr")};
            auto* stored{builder_.CreateLoad(union_ty->getElementType(0), tag_at, "tag")};
            return builder_.CreateIntCast(stored, tag_ty, false);
        })};
    if (inst.result) { set_local(*inst.result, tag); }
    return tag;
}

auto llvm_lowering::emit_set_union_tag(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    ASSERT(inst.variant, "Setting a union's tag names the variant");
    auto&      union_type{*inst.operands[0].type};
    const auto layout{types_.union_layout_of(union_type)};
    layout.tag.visit(
        [&](const gir::niche_filled& filled) {
            // The data variant is active whenever its payload holds one of its own values
            if (*inst.variant == filled.data_variant) { return; }
            builder_.CreateStore(niche_constant(filled.at, filled.value_of(*inst.variant)),
                                 niche_address(union_address(inst), filled.at));
        },
        [&](const gir::separate_tag&) {
            auto* union_ty{llvm::cast<llvm::StructType>(types_.translate(union_type))};
            auto* tag_at{builder_.CreateStructGEP(union_ty, union_address(inst), 0, "tag.ptr")};
            builder_.CreateStore(llvm::ConstantInt::get(union_ty->getElementType(0), *inst.variant),
                                 tag_at);
        });
}

auto llvm_lowering::emit_union_payload_ptr(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.type && inst.variant, "A union's payload address names the variant and its type");
    auto& union_type{*inst.operands[0].type};
    auto* at{[&]() -> llvm::Value* {
        // A void payload has no storage, so there is nothing to point at
        if (types_.translate(*inst.type)->isVoidTy()) {
            return llvm::UndefValue::get(types_.get_ptr_ty());
        }
        // A union that keeps its tag in a niche is its payload
        if (types_.union_layout_of(union_type).tag.is<gir::niche_filled>()) {
            return union_address(inst);
        }
        return builder_.CreateStructGEP(
            types_.translate(union_type), union_address(inst), 1, "payload.ptr");
    }()};
    if (inst.result) { set_local(*inst.result, at); }
    return at;
}

auto llvm_lowering::widened_constant(llvm::Constant* value, llvm::Type* ty) -> llvm::Constant* {
    if (value->getType() == ty) { return value; }
    if (auto* st{llvm::dyn_cast<llvm::StructType>(ty)}) {
        // A lone pointer is wrapped, so it stays an aggregate
        if (st->getNumElements() == 1 && st->getElementType(0) == value->getType()) {
            return llvm::ConstantStruct::get(st, {value});
        }

        // An array whose first element was widened is that element and then the rest
        auto*                        from{llvm::dyn_cast<llvm::ArrayType>(value->getType())};
        std::vector<llvm::Constant*> elems;
        if (from && from->getNumElements() > 1) {
            std::vector<llvm::Constant*> rest;
            for (u32 i{1}; i < from->getNumElements(); ++i) {
                rest.emplace_back(value->getAggregateElement(i));
            }
            auto* rest_ty{llvm::cast<llvm::ArrayType>(st->getElementType(1))};
            elems = {widened_constant(value->getAggregateElement(0U), st->getElementType(0)),
                     llvm::ConstantArray::get(rest_ty, rest)};
        } else {
            for (u32 i{0}; i < st->getNumElements(); ++i) {
                elems.emplace_back(
                    widened_constant(value->getAggregateElement(i), st->getElementType(i)));
            }
        }
        return llvm::ConstantStruct::get(st, elems);
    }

    auto* held{llvm::dyn_cast<llvm::ConstantInt>(value)};
    ASSERT(ty->isIntegerTy(), "Only a niche's integer is widened");
    return llvm::ConstantInt::get(ty, held ? held->getZExtValue() : 0);
}

auto llvm_lowering::with_scalar_at(llvm::Constant* whole, u64 offset, llvm::Constant* scalar)
    -> llvm::Constant* {
    const auto& dl{llvm_module_->getDataLayout()};
    auto*       ty{whole->getType()};
    const auto  elements{[&](u32 count) {
        std::vector<llvm::Constant*> out;
        for (u32 i{0}; i < count; ++i) { out.emplace_back(whole->getAggregateElement(i)); }
        return out;
    }};
    if (auto* st{llvm::dyn_cast<llvm::StructType>(ty)}) {
        const auto* placed{dl.getStructLayout(st)};
        const auto  i{placed->getElementContainingOffset(offset)};
        auto        elems{elements(st->getNumElements())};
        elems[i] = with_scalar_at(elems[i], offset - placed->getElementOffset(i), scalar);
        return llvm::ConstantStruct::get(st, elems);
    }
    if (auto* arr{llvm::dyn_cast<llvm::ArrayType>(ty)}) {
        const auto stride{dl.getTypeAllocSize(arr->getElementType()).getFixedValue()};
        const auto i{static_cast<usize>(offset / stride)};
        auto       elems{elements(static_cast<u32>(arr->getNumElements()))};
        elems[i] = with_scalar_at(elems[i], offset - (i * stride), scalar);
        return llvm::ConstantArray::get(arr, elems);
    }

    ASSERT(offset == 0 && ty == scalar->getType(), "A niche's scalar lies where its layout says");
    return scalar;
}

auto llvm_lowering::emit_address_of(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "AddressOf requires an operand");
    auto* val{lower_value(inst.operands[0])};
    if (inst.result) { set_local(*inst.result, val); }
    return val;
}

auto llvm_lowering::emit_deref(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "Deref requires an operand");
    auto* ptr{lower_value(inst.operands[0])};
    if (inst.result) { set_local(*inst.result, ptr); }
    return ptr;
}

auto llvm_lowering::emit_global_addr(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.callee_name, "global_addr requires the global's name");
    // Resolve by GIR name through `globals_` first to prevent ABI clash
    llvm::GlobalVariable* gv{nullptr};
    if (const auto it{globals_.find(*inst.callee_name)}; it != globals_.end()) {
        gv = llvm::dyn_cast<llvm::GlobalVariable>(it->second);
    }
    if (!gv) { gv = llvm_module_->getNamedGlobal(*inst.callee_name); }
    if (!gv) {
        for (const auto g : gir_module_->get_globals()) {
            if (g->name == *inst.callee_name) {
                gv = lower_global(*g);
                break;
            }
        }
    }
    if (inst.result) { set_local(*inst.result, gv); }
    return gv;
}

// `ptr + n` / `ptr - n` step by whole pointees, like C
auto llvm_lowering::emit_pointer_offset(const gir::instruction& inst) -> llvm::Value* {
    const auto& pointee{inst.operands[0].type->get_data().as<types::pointer>().underlying};
    auto*       base{lower_value(inst.operands[0])};
    auto*       offset{lower_value(inst.operands[1])};
    ASSERT(base && offset, "Pointer arithmetic operands must lower to non-null LLVM values");

    auto*      index_ty{llvm_module_->getDataLayout().getIntPtrType(context_)};
    const auto offset_int{inst.operands[1].type ? types::as_integer(*inst.operands[1].type)
                                                : stdx::option<types::integer>{}};
    const bool is_signed_offset{!offset_int || offset_int->is_signed};
    offset = builder_.CreateIntCast(offset, index_ty, is_signed_offset, "ptr.offset");
    if (inst.kind == gir::instruction_kind::SUB) { offset = builder_.CreateNeg(offset); }
    return builder_.CreateGEP(types_.translate(pointee), base, offset, "ptr.step");
}

namespace {

// Whether `t` is `u0`, whose every value is 0 and whose LLVM form holds no bits
[[nodiscard]] auto is_zero_bit_int(stdx::option<const types::type&> t) -> bool {
    return t && t->get_kind() == types::type_kind::INT && types::int_width(*t) == 0;
}

// A `u0` operand read as an integer: the constant 0
[[nodiscard]] auto as_int_operand(llvm::Value* v, stdx::option<const types::type&> t)
    -> llvm::Value* {
    if (!is_zero_bit_int(t)) { return v; }
    return llvm::ConstantInt::get(llvm::Type::getInt1Ty(v->getContext()), 0);
}

} // namespace

auto llvm_lowering::emit_binary(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.operands.size() >= 2, "Binary instruction requires at least 2 operands");
    if (is_zero_bit_int(inst.type)) {
        return llvm::ConstantAggregateZero::get(types_.translate(*inst.type));
    }
    const auto op0_ty{inst.operands[0].type};
    const auto op1_ty{inst.operands[1].type};
    const bool is_offset_op{inst.kind == gir::instruction_kind::ADD ||
                            inst.kind == gir::instruction_kind::SUB};
    if (is_offset_op && op0_ty && op0_ty->get_kind() == types::type_kind::POINTER) {
        return emit_pointer_offset(inst);
    }
    const bool is_shift{inst.kind == gir::instruction_kind::SHL ||
                        inst.kind == gir::instruction_kind::SHR};
    const auto peer_ty{is_shift ? op0_ty : concrete_peer_type(op0_ty, op1_ty)};
    auto*      lhs{as_int_operand(lower_value(inst.operands[0], peer_ty), op0_ty)};
    auto* rhs{as_int_operand(lower_value(inst.operands[1], is_shift ? op1_ty : peer_ty), op1_ty)};
    ASSERT(lhs && rhs, "Binary operands must lower to non-null LLVM values");

    const bool is_flt{is_float_type(inst, lhs)};
    const bool is_sgn{is_signed_type(constants(), inst)};

    if (is_shift && !is_flt) {
        rhs = fit_shift_amount(
            lhs, rhs, op1_ty && types::is_signed_integer(types::lane_type_of(*op1_ty)));
    } else if (!is_flt && lhs->getType() != rhs->getType()) {
        if (auto* lhs_int{llvm::dyn_cast<llvm::IntegerType>(lhs->getType())}) {
            if (auto* rhs_int{llvm::dyn_cast<llvm::IntegerType>(rhs->getType())}) {
                if (lhs_int->getBitWidth() < rhs_int->getBitWidth()) {
                    lhs = is_sgn ? builder_.CreateSExt(lhs, rhs_int, "arithext")
                                 : builder_.CreateZExt(lhs, rhs_int, "arithext");
                } else if (rhs_int->getBitWidth() < lhs_int->getBitWidth()) {
                    rhs = is_sgn ? builder_.CreateSExt(rhs, lhs_int, "arithext")
                                 : builder_.CreateZExt(rhs, lhs_int, "arithext");
                }
            }
        }
    }

    if (inst.is_saturating && !is_flt) { return emit_saturating_arith(inst, lhs, rhs, is_sgn); }
    if (inst.is_checked && !is_flt) {
        if (auto* checked{emit_checked_arith(inst, lhs, rhs, is_sgn)}) { return checked; }
    }

    switch (inst.kind) {
    case gir::instruction_kind::ADD:
        return is_flt ? builder_.CreateFAdd(lhs, rhs, "addtmp")
                      : builder_.CreateAdd(lhs, rhs, "addtmp");
    case gir::instruction_kind::SUB:
        return is_flt ? builder_.CreateFSub(lhs, rhs, "subtmp")
                      : builder_.CreateSub(lhs, rhs, "subtmp");
    case gir::instruction_kind::MUL:
        return is_flt ? builder_.CreateFMul(lhs, rhs, "multmp")
                      : builder_.CreateMul(lhs, rhs, "multmp");
    case gir::instruction_kind::DIV:
        if (is_flt) { return builder_.CreateFDiv(lhs, rhs, "divtmp"); }
        return is_sgn ? builder_.CreateSDiv(lhs, rhs, "divtmp")
                      : builder_.CreateUDiv(lhs, rhs, "divtmp");
    case gir::instruction_kind::MOD:
        if (is_flt) { return emit_frem(lhs, rhs); }
        return is_sgn ? builder_.CreateSRem(lhs, rhs, "modtmp")
                      : builder_.CreateURem(lhs, rhs, "modtmp");
    case gir::instruction_kind::AND: return builder_.CreateAnd(lhs, rhs, "andtmp");
    case gir::instruction_kind::OR:  return builder_.CreateOr(lhs, rhs, "ortmp");
    case gir::instruction_kind::XOR: return builder_.CreateXor(lhs, rhs, "xortmp");
    case gir::instruction_kind::SHL: {
        // Unchecked (`<<%`, or safety off): shifting every bit out leaves 0, not poison
        auto* int_ty{lhs->getType()};
        auto* in_range{builder_.CreateICmpULT(
            rhs, llvm::ConstantInt::get(rhs->getType(), int_ty->getScalarSizeInBits()))};
        auto* amount{
            builder_.CreateSelect(in_range, rhs, llvm::ConstantInt::get(rhs->getType(), 0))};
        return builder_.CreateSelect(
            in_range, builder_.CreateShl(lhs, amount, "shltmp"), llvm::ConstantInt::get(int_ty, 0));
    }
    case gir::instruction_kind::SHR:
        return is_sgn ? builder_.CreateAShr(lhs, rhs, "shrtmp")
                      : builder_.CreateLShr(lhs, rhs, "shrtmp");
    default: UNREACHABLE("Invalid instruction kind in emit_binary");
    }
}

auto llvm_lowering::emit_unary(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "Unary instruction requires an operand");
    if (is_zero_bit_int(inst.type)) {
        return llvm::ConstantAggregateZero::get(types_.translate(*inst.type));
    }
    auto* val{lower_value(inst.operands[0])};
    ASSERT(val, "Unary operand must lower to a non-null LLVM value");

    const bool is_flt{is_float_type(inst, val)};

    if (inst.is_checked && !is_flt && inst.kind == gir::instruction_kind::NEG &&
        val->getType()->isIntOrIntVectorTy()) {
        auto* int_min{llvm::ConstantInt::get(
            val->getType(), llvm::APInt::getSignedMinValue(val->getType()->getScalarSizeInBits()))};
        emit_arith_guard(builder_.CreateICmpEQ(val, int_min), "signed negation overflow", inst);
    }

    switch (inst.kind) {
    case gir::instruction_kind::NEG:
        return is_flt ? builder_.CreateFNeg(val, "negtmp") : builder_.CreateNeg(val, "negtmp");
    case gir::instruction_kind::NOT:    return builder_.CreateNot(val, "nottmp");
    case gir::instruction_kind::BITNOT: return builder_.CreateNot(val, "bitnottmp");
    default:                            UNREACHABLE("Invalid instruction kind in emit_unary");
    }
}

auto llvm_lowering::emit_comparison(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.operands.size() >= 2, "Comparison requires 2 operands");
    const auto op0_ty{inst.operands[0].type};
    const auto op1_ty{inst.operands[1].type};
    const auto peer_ty{concrete_peer_type(op0_ty, op1_ty)};
    auto*      lhs{as_int_operand(lower_value(inst.operands[0], peer_ty), peer_ty)};
    auto*      rhs{as_int_operand(lower_value(inst.operands[1], peer_ty), peer_ty)};
    ASSERT(lhs && rhs, "Comparison operands must lower to non-null LLVM values");

    // A `^fn(...)` is null exactly when its code half is
    const auto callable_code{[&](llvm::Value* v) -> llvm::Value* {
        const bool fat{(op0_ty && types::is_fat_callable(*op0_ty)) ||
                       (op1_ty && types::is_fat_callable(*op1_ty))};
        if (!fat || !v->getType()->isStructTy()) { return v; }
        return builder_.CreateExtractValue(v, {1U}, "callable.code");
    }};
    lhs = callable_code(lhs);
    rhs = callable_code(rhs);

    const bool is_flt{is_float_type(inst, lhs)};
    const bool is_sgn{is_signed_type(constants(), inst)};

    if (!is_flt && lhs->getType() != rhs->getType()) {
        if (auto* lhs_int{llvm::dyn_cast<llvm::IntegerType>(lhs->getType())}) {
            if (auto* rhs_int{llvm::dyn_cast<llvm::IntegerType>(rhs->getType())}) {
                if (lhs_int->getBitWidth() < rhs_int->getBitWidth()) {
                    lhs = is_sgn ? builder_.CreateSExt(lhs, rhs_int, "cmpext")
                                 : builder_.CreateZExt(lhs, rhs_int, "cmpext");
                } else if (rhs_int->getBitWidth() < lhs_int->getBitWidth()) {
                    rhs = is_sgn ? builder_.CreateSExt(rhs, lhs_int, "cmpext")
                                 : builder_.CreateZExt(rhs, lhs_int, "cmpext");
                }
            }
        }
    }

    // Every narrower float format is exactly representable in a wider one
    if (is_flt && lhs->getType() != rhs->getType() && lhs->getType()->isFloatingPointTy() &&
        rhs->getType()->isFloatingPointTy()) {
        if (lhs->getType()->getPrimitiveSizeInBits() < rhs->getType()->getPrimitiveSizeInBits()) {
            lhs = builder_.CreateFPExt(lhs, rhs->getType(), "cmpext");
        } else {
            rhs = builder_.CreateFPExt(rhs, lhs->getType(), "cmpext");
        }
    }

    if (is_flt) {
        switch (inst.kind) {
        case gir::instruction_kind::EQ: return builder_.CreateFCmpOEQ(lhs, rhs, "cmptmp");
        case gir::instruction_kind::NE:
            return builder_.CreateFCmpUNE(lhs, rhs, "cmptmp"); // NaN != anything
        case gir::instruction_kind::LT: return builder_.CreateFCmpOLT(lhs, rhs, "cmptmp");
        case gir::instruction_kind::LE: return builder_.CreateFCmpOLE(lhs, rhs, "cmptmp");
        case gir::instruction_kind::GT: return builder_.CreateFCmpOGT(lhs, rhs, "cmptmp");
        case gir::instruction_kind::GE: return builder_.CreateFCmpOGE(lhs, rhs, "cmptmp");
        default:                        UNREACHABLE("Invalid float comparison kind");
        }
    }

    if (is_sgn) {
        switch (inst.kind) {
        case gir::instruction_kind::EQ: return builder_.CreateICmpEQ(lhs, rhs, "cmptmp");
        case gir::instruction_kind::NE: return builder_.CreateICmpNE(lhs, rhs, "cmptmp");
        case gir::instruction_kind::LT: return builder_.CreateICmpSLT(lhs, rhs, "cmptmp");
        case gir::instruction_kind::LE: return builder_.CreateICmpSLE(lhs, rhs, "cmptmp");
        case gir::instruction_kind::GT: return builder_.CreateICmpSGT(lhs, rhs, "cmptmp");
        case gir::instruction_kind::GE: return builder_.CreateICmpSGE(lhs, rhs, "cmptmp");
        default:                        UNREACHABLE("Invalid signed comparison kind");
        }
    }

    switch (inst.kind) {
    case gir::instruction_kind::EQ: return builder_.CreateICmpEQ(lhs, rhs, "cmptmp");
    case gir::instruction_kind::NE: return builder_.CreateICmpNE(lhs, rhs, "cmptmp");
    case gir::instruction_kind::LT: return builder_.CreateICmpULT(lhs, rhs, "cmptmp");
    case gir::instruction_kind::LE: return builder_.CreateICmpULE(lhs, rhs, "cmptmp");
    case gir::instruction_kind::GT: return builder_.CreateICmpUGT(lhs, rhs, "cmptmp");
    case gir::instruction_kind::GE: return builder_.CreateICmpUGE(lhs, rhs, "cmptmp");
    default:                        UNREACHABLE("Invalid unsigned comparison kind");
    }
}

auto llvm_lowering::emit_cast(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "Cast instruction requires an operand");
    ASSERT(inst.type, "Cast instruction requires a target type");
    // The operand must lower as its own type, not the cast's target type
    auto* val{as_int_operand(lower_value(inst.operands[0]), inst.operands[0].type)};
    auto* target_ty{types_.translate(*inst.type)};
    ASSERT(val && target_ty, "Cast operand and target type must be valid");
    // Every value cast to `u0` is 0; whether it fit was checked before the cast
    if (is_zero_bit_int(inst.type)) { return llvm::ConstantAggregateZero::get(target_ty); }

    auto* src_ty{val->getType()};
    switch (inst.kind) {
    case gir::instruction_kind::INT_CAST: {
        const bool is_sgn{inst.operands[0].type && inst.operands[0].type->get_kind() ==
                                                       types::type_kind::COMPTIME_INT
                              ? !comptime_operand_is_nonnegative(constants(), inst.operands[0])
                              : is_signed_type(constants(), inst)};
        return builder_.CreateIntCast(val, target_ty, is_sgn);
    }
    case gir::instruction_kind::TRUNC_CAST: return builder_.CreateTrunc(val, target_ty, "trunc");
    case gir::instruction_kind::WIDEN_CAST: {
        const bool src_is_flt{src_ty->isFPOrFPVectorTy()};
        const bool dst_is_flt{target_ty->isFPOrFPVectorTy()};

        if (src_is_flt && dst_is_flt) { return builder_.CreateFPCast(val, target_ty, "fpcast"); }
        if (!src_is_flt && dst_is_flt) {
            return is_signed_type(constants(), inst)
                       ? builder_.CreateSIToFP(val, target_ty, "sitofp")
                       : builder_.CreateUIToFP(val, target_ty, "uitofp");
        }
        if (src_is_flt && !dst_is_flt) {
            const bool dst_is_sgn{types::is_signed_integer(types::lane_type_of(*inst.type))};
            if (inst.is_checked) { emit_float_to_int_guard(inst, val, target_ty, dst_is_sgn); }
            return dst_is_sgn ? builder_.CreateFPToSI(val, target_ty, "fptosi")
                              : builder_.CreateFPToUI(val, target_ty, "fptoui");
        }
        return builder_.CreateIntCast(val, target_ty, is_signed_type(constants(), inst));
    }
    case gir::instruction_kind::BIT_CAST: {
        if (!src_ty->isAggregateType() && !target_ty->isAggregateType()) {
            return builder_.CreateBitCast(val, target_ty, "bitcast");
        }
        // LLVM can't bitcast an array or struct (`u128` <-> `[2]u64`), so the bytes go through
        // a slot big enough for either view
        const auto& layout{llvm_module_->getDataLayout()};
        auto*       slot_ty{layout.getTypeAllocSize(src_ty) >= layout.getTypeAllocSize(target_ty)
                                ? src_ty
                                : target_ty};
        auto&       entry{builder_.GetInsertBlock()->getParent()->getEntryBlock()};
        llvm::IRBuilder<> entry_builder{&entry, entry.getFirstInsertionPt()};
        auto*             slot{entry_builder.CreateAlloca(slot_ty, nullptr, "bitcast.slot")};
        const auto        align{
            std::max(layout.getABITypeAlign(src_ty), layout.getABITypeAlign(target_ty))};
        slot->setAlignment(align);
        builder_.CreateAlignedStore(val, slot, align);
        return builder_.CreateAlignedLoad(target_ty, slot, align, "bitcast");
    }
    case gir::instruction_kind::PTR_CAST:
        return builder_.CreatePointerCast(val, target_ty, "ptrcast");
    case gir::instruction_kind::INT_FROM_PTR:
        return builder_.CreatePtrToInt(val, target_ty, "ptrtoint");
    case gir::instruction_kind::PTR_FROM_INT:
        return builder_.CreateIntToPtr(val, target_ty, "inttoptr");
    default: UNREACHABLE("Invalid cast instruction kind");
    }
}

auto llvm_lowering::emit_const(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(!inst.operands.empty(), "Const instruction requires an operand");
    auto* val{lower_value(inst.operands[0], inst.type)};
    if (inst.result) { set_local(*inst.result, val); }
    return val;
}

auto llvm_lowering::resolve_named_function(std::string_view ghoti_name) -> llvm::Function* {
    PROFILE_FUNCTION();
    if (const auto it{globals_.find(ghoti_name)}; it != globals_.end()) {
        if (auto* fn{llvm::dyn_cast<llvm::Function>(it->second)}) { return fn; }
    }
    return llvm_module_->getFunction(ghoti_name);
}

auto llvm_lowering::resolve_named_constant(std::string_view name) -> llvm::Constant* {
    PROFILE_FUNCTION();
    if (auto* fn{resolve_named_function(name)}) { return fn; }
    if (const auto it{globals_.find(name)}; it != globals_.end()) {
        if (auto* c{llvm::dyn_cast<llvm::Constant>(it->second)}) { return c; }
    }
    if (auto* gv{llvm_module_->getNamedGlobal(name)}) { return gv; }
    if (auto* val{llvm_module_->getNamedValue(name)}) {
        if (auto* c{llvm::dyn_cast<llvm::Constant>(val)}) { return c; }
    }
    if (gir_module_) {
        for (const auto g : gir_module_->get_globals()) {
            if (g->name == name || (!g->link_name.empty() && g->link_name == name)) {
                return lower_global(*g);
            }
        }
        for (const auto f : gir_module_->get_functions()) {
            if (f->get_name() == name ||
                (!f->get_link_name().empty() && f->get_link_name() == name)) {
                return declare_function(*f);
            }
        }
    }
    return nullptr;
}

// `@call(modifier, ...)`: finds the call lowering just made after `before` and marks it
auto llvm_lowering::apply_call_modifier(ast::call_modifier modifier,
                                        llvm::BasicBlock&  block,
                                        llvm::Instruction* before) -> void {
    llvm::CallInst* call{nullptr};
    for (auto it{block.rbegin()}; it != block.rend() && &*it != before; ++it) {
        if (auto* candidate{llvm::dyn_cast<llvm::CallInst>(&*it)};
            candidate && !llvm::isa<llvm::IntrinsicInst>(candidate)) {
            call = candidate;
            break;
        }
    }
    if (!call) { return; }
    switch (modifier) {
    case ast::call_modifier::NEVER_TAIL: call->setTailCallKind(llvm::CallInst::TCK_NoTail); break;
    case ast::call_modifier::ALWAYS_TAIL:
        call->setTailCallKind(llvm::CallInst::TCK_MustTail);
        break;
    case ast::call_modifier::NEVER_INLINE:  call->addFnAttr(llvm::Attribute::NoInline); break;
    case ast::call_modifier::ALWAYS_INLINE: call->addFnAttr(llvm::Attribute::AlwaysInline); break;
    case ast::call_modifier::AUTO:
    case ast::call_modifier::COMPILE_TIME:  break;
    }
}

auto llvm_lowering::emit_call(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    if (inst.callee_name) {
        if (auto* callee_fn{resolve_named_function(*inst.callee_name)}) {
            std::vector<llvm::Value*> args;
            args.reserve(inst.operands.size());
            auto* callee_fn_ty{callee_fn->getFunctionType()};
            for (const auto& op : inst.operands) {
                if (op.type && types::is_type_parameter_slot(*op.type)) { continue; }
                // An untyped `undefined` argument has no storage, like `void`
                if (op.type && op.type->get_kind() == types::type_kind::UNDEFINED) { continue; }
                auto* arg_val{lower_value(op)};
                if (!arg_val || arg_val->getType()->isVoidTy()) { continue; }
                if (op.type && op.type->get_kind() == types::type_kind::ARRAY &&
                    args.size() < callee_fn->getFunctionType()->getNumParams() &&
                    callee_fn->getFunctionType()
                        ->getParamType(static_cast<u32>(args.size()))
                        ->isStructTy()) {
                    if (const auto arr_data{op.type->get_data().as_opt<types::array>()}) {
                        auto*        slice_ty{types_.translate_slice_type()};
                        llvm::Value* slice_val{llvm::UndefValue::get(slice_ty)};
                        llvm::Value* ptr_val{arg_val};
                        if (!ptr_val->getType()->isPointerTy()) {
                            auto* tmp{
                                builder_.CreateAlloca(arg_val->getType(), nullptr, "arr.tmp")};
                            builder_.CreateStore(arg_val, tmp);
                            ptr_val = tmp;
                        }
                        slice_val = builder_.CreateInsertValue(
                            slice_val, ptr_val, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
                        slice_val = builder_.CreateInsertValue(
                            slice_val,
                            usize_const(static_cast<u64>(arr_data->len)),
                            {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
                        arg_val = slice_val;
                    }
                } else {
                    arg_val = load_aggregate_arg(op, arg_val);
                }
                if (args.size() >= callee_fn_ty->getNumParams() && callee_fn_ty->isVarArg()) {
                    arg_val = promote_c_variadic_arg(arg_val, op.type);
                }
                args.emplace_back(arg_val);
            }
            const bool is_void{!inst.type || inst.type->get_kind() == types::type_kind::VOID_ ||
                               inst.type->get_kind() == types::type_kind::NORETURN};

            auto* call_inst{builder_.CreateCall(callee_fn, args, is_void ? "" : "calltmp")};
            call_inst->setCallingConv(callee_fn->getCallingConv());
            // The callee trusts a `signext`/`zeroext` argument to arrive extended, so the call
            // must carry the same return and parameter attributes its definition has
            const auto                      callee_attrs{callee_fn->getAttributes()};
            std::vector<llvm::AttributeSet> param_attrs;
            param_attrs.reserve(callee_fn_ty->getNumParams());
            for (u32 i{0}; i < callee_fn_ty->getNumParams(); ++i) {
                param_attrs.emplace_back(callee_attrs.getParamAttrs(i));
            }
            call_inst->setAttributes(llvm::AttributeList::get(callee_fn->getContext(),
                                                              llvm::AttributeSet{},
                                                              callee_attrs.getRetAttrs(),
                                                              param_attrs));
            if (inst.result && !is_void) { set_local(*inst.result, call_inst); }
            emit_testing_abort_check(*callee_fn);
            return call_inst;
        }
    }

    ASSERT(!inst.operands.empty(), "Indirect call requires callee operand");
    auto* callee_val{lower_value(inst.operands[0])};
    ASSERT(inst.operands[0].type, "Indirect callee must have function type");
    const auto ind_fn_data{types::signature_of(*inst.operands[0].type)};
    ASSERT(ind_fn_data, "Indirect callee must have function type");
    // A folded `const f: fn(...) = g;` reaches here as `g` itself: call it directly
    const bool is_erased{ind_fn_data->erased && !llvm::isa<llvm::Function>(callee_val)};
    auto*      fn_ty{is_erased ? erased_code_type(*ind_fn_data)
                               : types_.translate_function_type(*ind_fn_data)};

    std::vector<llvm::Value*> args;
    args.reserve(inst.operands.size());
    if (is_erased) {
        auto* fat_ty{types_.translate(*inst.operands[0].type)};
        if (callee_val->getType()->isPointerTy()) {
            callee_val = builder_.CreateLoad(fat_ty, callee_val, "callable");
        }
        args.emplace_back(builder_.CreateExtractValue(callee_val, {0U}, "callable.ctx"));
        callee_val = builder_.CreateExtractValue(callee_val, {1U}, "callable.code");
    }
    for (const auto& operand : inst.operands | std::views::drop(1)) {
        // Match the direct-callee branch above
        if (operand.type && types::is_type_parameter_slot(*operand.type)) { continue; }
        if (operand.type && operand.type->get_kind() == types::type_kind::UNDEFINED) { continue; }
        auto* arg_val{lower_value(operand)};
        if (!arg_val || arg_val->getType()->isVoidTy()) { continue; }
        arg_val = load_aggregate_arg(operand, arg_val);
        if (args.size() >= fn_ty->getNumParams() && fn_ty->isVarArg()) {
            arg_val = promote_c_variadic_arg(arg_val, operand.type);
        }
        args.emplace_back(arg_val);
    }

    const bool is_void{!inst.type || inst.type->get_kind() == types::type_kind::VOID_ ||
                       inst.type->get_kind() == types::type_kind::NORETURN};
    auto*      call_inst{builder_.CreateCall(fn_ty, callee_val, args, is_void ? "" : "calltmp")};
    const u32  first_param{is_erased ? 1U : 0U};
    call_inst->setAttributes(with_reference_attributes(
        with_integer_extensions(call_inst->getAttributes(), *ind_fn_data, first_param),
        *ind_fn_data,
        first_param));
    // An erased callable's code is a closure body or a trampoline
    call_inst->setCallingConv(
        to_llvm_callconv(is_erased ? ast::calling_convention::AUTO : ind_fn_data->conv,
                         llvm::Triple{llvm_module_->getTargetTriple()}));
    if (inst.result && !is_void) { set_local(*inst.result, call_inst); }
    return call_inst;
}

// LLVM's generic `va_arg` expansion steps Win64's 8-byte slots by the type's own size, so walk
// them by hand the way clang does; larger or odd-sized values are passed by reference
auto llvm_lowering::emit_va_arg(llvm::Value* list, llvm::Type* ty) -> llvm::Value* {
    const llvm::Triple triple{llvm_module_->getTargetTriple()};
    if (!triple.isOSWindows() || triple.getArch() != llvm::Triple::x86_64) {
        return builder_.CreateVAArg(list, ty, "vaarg");
    }

    constexpr u64 win64_slot_size{8};
    const auto&   layout{llvm_module_->getDataLayout()};
    const auto    size{layout.getTypeAllocSize(ty).getFixedValue()};
    const bool    by_reference{size > win64_slot_size || !llvm::isPowerOf2_64(size)};

    auto* ptr_ty{types_.get_ptr_ty()};
    auto* slot{builder_.CreateLoad(ptr_ty, list, "va.slot")};
    auto* next{builder_.CreateConstInBoundsGEP1_64(
        builder_.getInt8Ty(), slot, win64_slot_size, "va.next")};
    builder_.CreateStore(next, list);
    auto* value_addr{by_reference ? builder_.CreateLoad(ptr_ty, slot, "va.indirect") : slot};
    return builder_.CreateLoad(ty, value_addr, "vaarg");
}

// C's default argument promotions: a variadic slot never carries a sub-`int` integer or a `float`
auto llvm_lowering::promote_c_variadic_arg(llvm::Value* arg_val, stdx::option<types::type&> type)
    -> llvm::Value* {
    auto* arg_ty{arg_val->getType()};
    if (arg_ty->isIntegerTy() && arg_ty->getIntegerBitWidth() < 32) {
        bool is_signed{false};
        if (type) {
            if (const auto int_info{types::as_integer(*type)}) { is_signed = int_info->is_signed; }
        }
        return builder_.CreateIntCast(arg_val, builder_.getInt32Ty(), is_signed, "vararg.promote");
    }
    if (arg_ty->isHalfTy() || arg_ty->isBFloatTy() || arg_ty->isFloatTy()) {
        return builder_.CreateFPExt(arg_val, builder_.getDoubleTy(), "vararg.promote");
    }
    return arg_val;
}

auto llvm_lowering::load_aggregate_arg(const gir::value& op, llvm::Value* arg_val) -> llvm::Value* {
    if (!op.type || !arg_val->getType()->isPointerTy()) { return arg_val; }
    const auto kind{op.type->get_kind()};
    const bool by_value_aggregate{
        kind == types::type_kind::STRUCT || kind == types::type_kind::UNION ||
        kind == types::type_kind::SLICE || kind == types::type_kind::CLOSURE ||
        types::is_fat_callable(*op.type)};
    if (!by_value_aggregate) { return arg_val; }
    return builder_.CreateLoad(types_.translate(*op.type), arg_val, "struct_arg");
}

auto llvm_lowering::integer_extension(const types::type& type)
    -> stdx::option<llvm::Attribute::AttrKind> {
    if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
        return integer_extension(en->underlying);
    }
    auto* llvm_ty{types_.translate(type)};
    if (!llvm_ty->isIntegerTy() || llvm_ty->getIntegerBitWidth() > 32) { return stdx::none; }

    const auto rule{narrow_int_rule_for(llvm::Triple{llvm_module_->getTargetTriple()})};
    if (llvm_ty->getIntegerBitWidth() == 32) {
        if (rule != narrow_int_rule::ALL_AND_RV64_WORD) { return stdx::none; }
        return llvm::Attribute::SExt;
    }
    if (rule == narrow_int_rule::NONE) { return stdx::none; }
    if (type.get_kind() == types::type_kind::BOOL) { return llvm::Attribute::ZExt; }
    if (rule == narrow_int_rule::BOOL_ONLY) { return stdx::none; }
    return types::is_signed_integer(type) ? llvm::Attribute::SExt : llvm::Attribute::ZExt;
}

auto llvm_lowering::with_integer_extensions(llvm::AttributeList    attrs,
                                            const types::function& fn,
                                            u32 first_param) -> llvm::AttributeList {
    auto& context{llvm_module_->getContext()};
    if (const auto ext{integer_extension(fn.return_type)}) {
        attrs = attrs.addRetAttribute(context, *ext);
    }
    u32 idx{first_param};
    for (const auto param : fn.params) {
        if (types_.translate(*param)->isVoidTy()) { continue; }
        if (const auto ext{integer_extension(*param)}) {
            attrs = attrs.addParamAttribute(context, idx, *ext);
        }
        ++idx;
    }
    return attrs;
}

auto llvm_lowering::constant_range(const types::valid_range& valid)
    -> stdx::option<llvm::ConstantRange> {
    if (valid.spare() == 0) { return stdx::none; }
    const auto wide{[&](u128 value) {
        const std::array<u64, 2> words{static_cast<u64>(value), static_cast<u64>(value >> 64)};
        return llvm::APInt{valid.bits, words};
    }};
    return llvm::ConstantRange{wide(valid.start), wide(valid.spare_at(0))};
}

auto llvm_lowering::enum_range(const types::type& type) -> stdx::option<llvm::ConstantRange> {
    const auto en{type.get_data().as_opt<types::enum_t>()};
    return en && en->valid ? constant_range(*en->valid) : stdx::none;
}

auto llvm_lowering::with_reference_attributes(llvm::AttributeList    attrs,
                                              const types::function& fn,
                                              u32 first_param) -> llvm::AttributeList {
    auto& context{llvm_module_->getContext()};
    // A reference is never null and its referent sits at its natural alignment
    const auto attributes{[&](const types::type& type) -> stdx::option<llvm::AttrBuilder> {
        // An enum that C never hands over holds only its declared values
        if (const auto range{enum_range(type)};
            range && fn.conv == ast::calling_convention::AUTO &&
            types_.translate(type)->isIntegerTy(range->getBitWidth())) {
            llvm::AttrBuilder builder{context};
            builder.addRangeAttr(*range);
            return builder;
        }

        const auto reference{type.get_data().as_opt<types::reference>()};
        // A `&dyn I` is a fat value, not a pointer
        if (!reference || !types_.translate(type)->isPointerTy()) { return stdx::none; }
        llvm::AttrBuilder builder{context};
        builder.addAttribute(llvm::Attribute::NonNull);
        auto* referent{types_.translate(reference->underlying)};
        if (referent->isSized() && !referent->isVoidTy()) {
            builder.addAlignmentAttr(
                llvm::Align{gir::align_of(reference->underlying, types_.target_layout())});
        }
        return builder;
    }};

    if (const auto ret{attributes(fn.return_type)}) {
        attrs = attrs.addRetAttributes(context, *ret);
    }
    u32 idx{first_param};
    for (const auto param : fn.params) {
        if (types_.translate(*param)->isVoidTy()) { continue; }
        if (const auto added{attributes(*param)}) {
            attrs = attrs.addParamAttributes(context, idx, *added);
        }
        ++idx;
    }
    return attrs;
}

auto llvm_lowering::erased_code_type(const types::function& fn) -> llvm::FunctionType* {
    auto*                    thin_ty{types_.translate_function_type(fn)};
    std::vector<llvm::Type*> params{types_.get_ptr_ty()};
    params.insert(params.end(), thin_ty->param_begin(), thin_ty->param_end());
    return llvm::FunctionType::get(thin_ty->getReturnType(), params, false);
}

auto llvm_lowering::get_or_create_fn_trampoline(const types::function& fn) -> llvm::Function* {
    auto* thin_ty{types_.translate_function_type(fn)};
    if (const auto it{fn_trampolines_.find(thin_ty)}; it != fn_trampolines_.end()) {
        return it->second;
    }

    auto* trampoline{llvm::Function::Create(erased_code_type(fn),
                                            llvm::GlobalValue::InternalLinkage,
                                            private_symbol_name("fn_trampoline"),
                                            llvm_module_.get())};
    trampoline->setCallingConv(to_llvm_callconv(ast::calling_convention::AUTO,
                                                llvm::Triple{llvm_module_->getTargetTriple()}));
    fn_trampolines_.emplace(thin_ty, trampoline);

    const llvm::IRBuilderBase::InsertPointGuard guard{builder_};
    builder_.SetInsertPoint(llvm::BasicBlock::Create(context_, "entry", trampoline));
    // Made while another function is lowered, whose locations aren't this one's
    builder_.SetCurrentDebugLocation(llvm::DebugLoc{});
    std::vector<llvm::Value*> forwarded;
    for (auto& arg : trampoline->args() | std::views::drop(1)) { forwarded.emplace_back(&arg); }
    auto* call{builder_.CreateCall(thin_ty, trampoline->getArg(0), forwarded)};
    call->setCallingConv(to_llvm_callconv(fn.conv, llvm::Triple{llvm_module_->getTargetTriple()}));
    call->setTailCall();
    if (thin_ty->getReturnType()->isVoidTy()) {
        builder_.CreateRetVoid();
    } else {
        builder_.CreateRet(call);
    }
    return trampoline;
}

auto llvm_lowering::emit_make_callable(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.type && !inst.operands.empty(), "make_callable requires a type and a context");
    const auto fn{types::fat_callable_fn(*inst.type)};
    ASSERT(fn, "make_callable must produce an erased fn");

    auto*        fat_ty{types_.translate(*inst.type)};
    auto*        ctx{lower_value(inst.operands[0])};
    llvm::Value* code{inst.callee_name ? resolve_named_function(*inst.callee_name)
                                       : get_or_create_fn_trampoline(*fn)};
    ASSERT(ctx && code, "make_callable operands must lower");

    llvm::Value* fat{llvm::PoisonValue::get(fat_ty)};
    fat = builder_.CreateInsertValue(fat, ctx, {0U});
    fat = builder_.CreateInsertValue(fat, code, {1U}, "callable");
    if (inst.result) { set_local(*inst.result, fat); }
    return fat;
}

auto llvm_lowering::scalarize(
    llvm::Type*                                                    result_ty,
    llvm::ArrayRef<llvm::Value*>                                   operands,
    llvm::function_ref<llvm::Value*(llvm::ArrayRef<llvm::Value*>)> scalar_op) -> llvm::Value* {
    const auto                lanes{llvm::cast<llvm::FixedVectorType>(result_ty)->getNumElements()};
    llvm::Value*              result{llvm::PoisonValue::get(result_ty)};
    std::vector<llvm::Value*> lane_args(operands.size());
    for (u32 lane{0}; lane < lanes; ++lane) {
        for (usize i{0}; i < operands.size(); ++i) {
            lane_args[i] = builder_.CreateExtractElement(operands[i], lane);
        }
        result = builder_.CreateInsertElement(result, scalar_op(lane_args), lane);
    }
    return result;
}

auto llvm_lowering::reload_as_vector(llvm::Value* from, llvm::Type* to) -> llvm::Value* {
    auto* load{llvm::dyn_cast<llvm::LoadInst>(from)};
    if (!load || !load->isSimple() || !to->isVectorTy() ||
        load->getParent() != builder_.GetInsertBlock()) {
        return nullptr;
    }

    // A lane with padding, like `bool`'s `i1`, isn't laid out as its array element is
    auto*       lane{to->getScalarType()};
    const auto& layout{llvm_module_->getDataLayout()};
    if (from->getType()->getArrayElementType() != lane ||
        layout.getTypeSizeInBits(lane) != layout.getTypeAllocSizeInBits(lane)) {
        return nullptr;
    }

    // Nothing since the load may have written the array
    for (auto it{std::next(load->getIterator())}; it != builder_.GetInsertPoint(); ++it) {
        if (it->mayWriteToMemory()) { return nullptr; }
    }
    return builder_.CreateAlignedLoad(to, load->getPointerOperand(), load->getAlign());
}

auto llvm_lowering::emit_repack(llvm::Value* from, llvm::Type* to) -> llvm::Value* {
    // One vector load instead of a load and an insert per lane, which not every target folds
    if (auto* reloaded{reload_as_vector(from, to)}) { return reloaded; }

    const bool   to_vector{to->isVectorTy()};
    const auto   lanes{to_vector ? llvm::cast<llvm::FixedVectorType>(to)->getNumElements()
                                 : static_cast<u32>(to->getArrayNumElements())};
    llvm::Value* result{llvm::PoisonValue::get(to)};
    for (u32 lane{0}; lane < lanes; ++lane) {
        result = to_vector ? builder_.CreateInsertElement(
                                 result, builder_.CreateExtractValue(from, {lane}), lane)
                           : builder_.CreateInsertValue(
                                 result, builder_.CreateExtractElement(from, lane), {lane});
    }
    return result;
}

auto llvm_lowering::emit_reduce(const gir::instruction& inst, llvm::Value* vec) -> llvm::Value* {
    const auto& lane{types::lane_type_of(*inst.operands[0].type)};
    const bool  is_flt{types::is_float(lane.get_kind())};
    const bool  is_sgn{types::is_signed_integer(lane)};
    auto*       lane_ty{vec->getType()->getScalarType()};
    // A float sum or product folds its lanes in any order; `std.simd.reduce_ordered` keeps it
    const auto reassociated{[](llvm::Value* reduction) {
        llvm::cast<llvm::Instruction>(reduction)->setHasAllowReassoc(true);
        return reduction;
    }};
    switch (static_cast<gir::reduce_op>(inst.lane_op.value_or(0))) {
    case gir::reduce_op::ADD:
        if (!is_flt) { return builder_.CreateAddReduce(vec); }
        return reassociated(
            builder_.CreateFAddReduce(llvm::ConstantFP::getNegativeZero(lane_ty), vec));
    case gir::reduce_op::MUL:
        if (!is_flt) { return builder_.CreateMulReduce(vec); }
        return reassociated(builder_.CreateFMulReduce(llvm::ConstantFP::get(lane_ty, 1.0), vec));
    case gir::reduce_op::AND: return builder_.CreateAndReduce(vec);
    case gir::reduce_op::OR:  return builder_.CreateOrReduce(vec);
    case gir::reduce_op::XOR: return builder_.CreateXorReduce(vec);
    case gir::reduce_op::MIN:
        if (is_flt) { return builder_.CreateFPMinReduce(vec); }
        return builder_.CreateIntMinReduce(vec, is_sgn);
    case gir::reduce_op::MAX:
        if (is_flt) { return builder_.CreateFPMaxReduce(vec); }
        return builder_.CreateIntMaxReduce(vec, is_sgn);
    default: UNREACHABLE("Unknown reduce op");
    }
}

auto llvm_lowering::emit_vector_op(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.type, "A vector instruction has a result type");
    auto*      result_ty{types_.translate(*inst.type)};
    const auto lane_operand{[&](usize idx) -> llvm::Value* {
        return lower_value(inst.operands[idx], types::lane_type_of(*inst.operands[0].type));
    }};
    switch (inst.kind) {
    case gir::instruction_kind::SPLAT: {
        auto* scalar{lower_value(inst.operands[0], types::lane_type_of(*inst.type))};
        return builder_.CreateVectorSplat(
            llvm::cast<llvm::FixedVectorType>(result_ty)->getElementCount(), scalar, "splat");
    }
    case gir::instruction_kind::EXTRACT_LANE:
        return builder_.CreateExtractElement(
            lower_value(inst.operands[0]), lower_value(inst.operands[1]), "lane");
    case gir::instruction_kind::INSERT_LANE:
        return builder_.CreateInsertElement(
            lower_value(inst.operands[0]), lane_operand(2), lower_value(inst.operands[1]), "lanes");
    case gir::instruction_kind::REPACK:
        return emit_repack(lower_value(inst.operands[0]), result_ty);
    case gir::instruction_kind::SHUFFLE: {
        llvm::SmallVector<i32, 16> mask;
        for (const auto& entry : inst.operands | std::views::drop(2)) {
            const auto idx{entry.literal_opt<i64>(constants())};
            mask.emplace_back(idx ? static_cast<i32>(*idx) : llvm::PoisonMaskElem);
        }
        // Operands of different lengths are padded to the longer one's
        auto*      a{lower_value(inst.operands[0])};
        auto*      b{lower_value(inst.operands[1], inst.operands[0].type)};
        const auto lanes_of{[](llvm::Value* v) {
            return llvm::cast<llvm::FixedVectorType>(v->getType())->getNumElements();
        }};
        const auto widest{std::max(lanes_of(a), lanes_of(b))};
        const auto widen{[&](llvm::Value* v) -> llvm::Value* {
            const auto have{lanes_of(v)};
            if (have == widest) { return v; }
            llvm::SmallVector<i32, 16> identity;
            for (u32 i{0}; i < widest; ++i) {
                identity.emplace_back(i < have ? static_cast<i32>(i) : llvm::PoisonMaskElem);
            }
            return builder_.CreateShuffleVector(v, identity, "widen");
        }};
        return builder_.CreateShuffleVector(widen(a), widen(b), mask, "shuffle");
    }
    case gir::instruction_kind::SELECT:
        return builder_.CreateSelect(lower_value(inst.operands[0]),
                                     lower_value(inst.operands[1], inst.type),
                                     lower_value(inst.operands[2], inst.type),
                                     "select");
    case gir::instruction_kind::LOOKUP: {
        auto*      table{lower_value(inst.operands[0])};
        auto*      indices{lower_value(inst.operands[1])};
        const auto len{llvm::cast<llvm::FixedVectorType>(table->getType())->getNumElements()};
        if (llvm::Triple{llvm_module_->getTargetTriple()}.isAArch64()) {
            return emit_neon_lookup(table, indices, len);
        }

        // Lane by lane, the shape x86 selects into `pshufb` and `vpshufb`
        llvm::Value* looked{llvm::PoisonValue::get(table->getType())};
        for (u32 i{0}; i < len; ++i) {
            auto* index{builder_.CreateExtractElement(indices, builder_.getInt32(i))};
            looked = builder_.CreateInsertElement(
                looked, builder_.CreateExtractElement(table, index), builder_.getInt32(i));
        }
        // An index past the table reads 0, where the lane above read poison
        auto* in_range{
            builder_.CreateICmpULT(indices, llvm::ConstantInt::get(indices->getType(), len))};
        return builder_.CreateSelect(
            in_range, looked, llvm::Constant::getNullValue(table->getType()), "lookup");
    }
    case gir::instruction_kind::REDUCE: return emit_reduce(inst, lower_value(inst.operands[0]));
    default:                            UNREACHABLE("Not a vector instruction");
    }
}

// AArch64's `tbl` reads 0 for an index past its 16, 32 or 64 table bytes, as `@vectorLookup` does
auto llvm_lowering::emit_neon_lookup(llvm::Value* table, llvm::Value* indices, u32 len)
    -> llvm::Value* {
    const auto slice{[&](llvm::Value* v, u32 from, u32 count) {
        llvm::SmallVector<i32, 16> mask;
        for (u32 i{0}; i < count; ++i) { mask.emplace_back(static_cast<i32>(from + i)); }
        return builder_.CreateShuffleVector(v, mask);
    }};

    // An 8-byte table reads zeros above its end, which an index of 8 to 15 then finds
    if (len == 8) {
        llvm::SmallVector<i32, 16> widen;
        for (u32 i{0}; i < 16; ++i) { widen.emplace_back(static_cast<i32>(i)); }
        auto* padded{builder_.CreateShuffleVector(
            table, llvm::Constant::getNullValue(table->getType()), widen)};
        auto* tbl{llvm::Intrinsic::getOrInsertDeclaration(
            llvm_module_.get(), llvm::Intrinsic::aarch64_neon_tbl1, {indices->getType()})};
        return builder_.CreateCall(tbl, {padded, indices}, "lookup");
    }

    const auto                id{len == 16   ? llvm::Intrinsic::aarch64_neon_tbl1
                                 : len == 32 ? llvm::Intrinsic::aarch64_neon_tbl2
                                             : llvm::Intrinsic::aarch64_neon_tbl4};
    std::vector<llvm::Value*> quarters;
    for (u32 at{0}; at < len; at += 16) { quarters.emplace_back(slice(table, at, 16)); }
    auto* chunk_ty{llvm::FixedVectorType::get(builder_.getInt8Ty(), 16)};
    auto* tbl{llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), id, {chunk_ty})};

    // Each 16 indices read the whole table, then the halves join pairwise back up
    std::vector<llvm::Value*> parts;
    for (u32 at{0}; at < len; at += 16) {
        auto args{quarters};
        args.emplace_back(slice(indices, at, 16));
        parts.emplace_back(builder_.CreateCall(tbl, args));
    }
    while (parts.size() > 1) {
        std::vector<llvm::Value*> joined;
        for (usize i{0}; i < parts.size(); i += 2) {
            const auto width{
                llvm::cast<llvm::FixedVectorType>(parts[i]->getType())->getNumElements()};
            llvm::SmallVector<i32, 64> both;
            for (u32 j{0}; j < 2 * width; ++j) { both.emplace_back(static_cast<i32>(j)); }
            joined.emplace_back(builder_.CreateShuffleVector(parts[i], parts[i + 1], both));
        }
        parts = std::move(joined);
    }
    return parts.front();
}

auto llvm_lowering::emit_byte_swap(llvm::Value* value) -> llvm::Value* {
    auto*      type{value->getType()};
    const auto bits{type->getScalarSizeInBits()};
    if (bits == 8) { return value; }

    // `llvm.bswap` takes an even number of bytes, so an odd count swaps in a byte wider and
    // shifts the empty byte back out
    if ((bits / 8) % 2 == 0) {
        auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
            llvm_module_.get(), llvm::Intrinsic::bswap, {type})};
        return builder_.CreateCall(fn, {value});
    }

    auto* wide{type->getWithNewBitWidth(bits + 8)};
    auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
        llvm_module_.get(), llvm::Intrinsic::bswap, {wide})};
    auto* swapped{builder_.CreateCall(fn, {builder_.CreateZExt(value, wide)})};
    return builder_.CreateTrunc(builder_.CreateLShr(swapped, llvm::ConstantInt::get(wide, 8)),
                                type);
}

auto llvm_lowering::fixup_bit_count_result(llvm::Value* res, stdx::option<types::type&> target)
    -> llvm::Value* {
    if (!target) { return res; }
    auto* target_ty{types_.translate(*target)};
    if (!target_ty || res->getType() == target_ty) { return res; }
    const auto res_bits{res->getType()->getScalarSizeInBits()};
    const auto target_bits{target_ty->getScalarSizeInBits()};
    if (target_bits > res_bits) { return builder_.CreateZExt(res, target_ty); }
    if (target_bits < res_bits) { return builder_.CreateTrunc(res, target_ty); }
    return res;
}

// `*.with.overflow` on vectors, spelled out: x86's fast instruction selector rejects the intrinsics
auto llvm_lowering::emit_vector_overflow(syntax::builtin_t op,
                                         llvm::Value*      a,
                                         llvm::Value*      b,
                                         bool is_signed) -> std::pair<llvm::Value*, llvm::Value*> {
    auto* zero{llvm::Constant::getNullValue(a->getType())};
    switch (op) {
    case syntax::builtin_t::ADD_WITH_OVERFLOW: {
        auto* sum{builder_.CreateAdd(a, b)};
        // Signed: both operands' signs differ from the sum's. Unsigned: the sum wrapped below `a`
        auto* overflow{is_signed
                           ? builder_.CreateICmpSLT(builder_.CreateAnd(builder_.CreateXor(a, sum),
                                                                       builder_.CreateXor(b, sum)),
                                                    zero)
                           : builder_.CreateICmpULT(sum, a)};
        return {sum, overflow};
    }
    case syntax::builtin_t::SUB_WITH_OVERFLOW: {
        auto* diff{builder_.CreateSub(a, b)};
        auto* overflow{is_signed
                           ? builder_.CreateICmpSLT(builder_.CreateAnd(builder_.CreateXor(a, b),
                                                                       builder_.CreateXor(a, diff)),
                                                    zero)
                           : builder_.CreateICmpULT(a, b)};
        return {diff, overflow};
    }
    default: {
        // The product in twice the width overflowed when it doesn't survive narrowing back
        const auto bits{a->getType()->getScalarSizeInBits()};
        auto*      wide_ty{a->getType()->getWithNewType(builder_.getIntNTy(bits * 2))};
        auto*      wide{builder_.CreateMul(builder_.CreateIntCast(a, wide_ty, is_signed),
                                           builder_.CreateIntCast(b, wide_ty, is_signed))};
        auto*      product{builder_.CreateTrunc(wide, a->getType())};
        auto*      overflow{
            builder_.CreateICmpNE(builder_.CreateIntCast(product, wide_ty, is_signed), wide)};
        return {product, overflow};
    }
    }
}

auto llvm_lowering::emit_frem(llvm::Value* lhs, llvm::Value* rhs) -> llvm::Value* {
    auto*       type{lhs->getType()};
    const auto  format{llvm_float_format(type)};
    const auto& triple{llvm_module_->getTargetTriple()};
    if (!needs_named_math_call(triple, format)) { return builder_.CreateFRem(lhs, rhs, "modtmp"); }
    if (type->isVectorTy()) {
        return scalarize(type, {lhs, rhs}, [&](llvm::ArrayRef<llvm::Value*> lanes) {
            return emit_frem(lanes[0], lanes[1]);
        });
    }
    // LLVM would call `fmodl`, which is `long double`'s and not this type's
    auto* fn_type{llvm::FunctionType::get(type, {type, type}, false)};
    auto  callee{llvm_module_->getOrInsertFunction(fmod_libcall_name(triple, format), fn_type)};
    auto* call{builder_.CreateCall(callee, {lhs, rhs}, "modtmp")};
    call->addFnAttr(llvm::Attribute::NoBuiltin);
    return call;
}

auto llvm_lowering::emit_math_call(math_function function, llvm::Value* operand) -> llvm::Value* {
    auto*      type{operand->getType()};
    const auto format{llvm_float_format(type)};
    // Exact operations: LLVM's intrinsics, and its folding of them, give the one right answer,
    // except where LLVM would call them by a `long double` name that isn't this type's
    const auto exact{[&] -> stdx::option<llvm::Intrinsic::ID> {
        // x87's `fsqrt` is exact, so only f80 `floor`/`ceil` need MSVC's named routines
        const bool native_sqrt{function == math_function::SQRT && format == float_format::X87};
        if (!native_sqrt && needs_named_math_call(llvm_module_->getTargetTriple(), format)) {
            return stdx::none;
        }
        switch (function) {
        case math_function::SQRT:  return llvm::Intrinsic::sqrt;
        case math_function::FLOOR: return llvm::Intrinsic::floor;
        case math_function::CEIL:  return llvm::Intrinsic::ceil;
        case math_function::TRUNC: return llvm::Intrinsic::trunc;
        default:                   return stdx::none;
        }
    }()};
    if (exact) {
        auto* fn{llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), *exact, {type})};
        return builder_.CreateCall(fn, {operand});
    }

    // The named routines take one lane at a time
    if (type->isVectorTy()) {
        return scalarize(type, {operand}, [&](llvm::ArrayRef<llvm::Value*> lanes) {
            return emit_math_call(function, lanes[0]);
        });
    }

    // `f16` has no routine of its own; it goes through `f32` like LLVM's own libcalls do
    if (type->isHalfTy()) {
        auto* widened{builder_.CreateFPExt(operand, builder_.getFloatTy(), "math.ext")};
        return builder_.CreateFPTrunc(emit_math_call(function, widened), type, "math.trunc");
    }

    // A direct, `nobuiltin` call rather than `llvm.sin` and friends: LLVM folds those with the
    // host's libm, which would replace a correctly rounded constant with a host-dependent one
    const auto name{math_libcall_name(llvm_module_->getTargetTriple(), function, format)};
    auto*      fn_type{llvm::FunctionType::get(type, {type}, false)};
    auto       callee{llvm_module_->getOrInsertFunction(name, fn_type)};
    auto*      call{builder_.CreateCall(callee, {operand})};
    call->addFnAttr(llvm::Attribute::NoBuiltin);
    return call;
}

auto llvm_lowering::emit_builtin_call(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    stdx::option<syntax::builtin_t> builtin_tok;
    if (inst.callee_name) {
        builtin_tok = syntax::builtin_from_name(*inst.callee_name);
        if (!builtin_tok && !inst.callee_name->starts_with('@')) {
            const auto at_name{fmt::format("@{}", *inst.callee_name)};
            builtin_tok = syntax::builtin_from_name(at_name);
        }
    }

    if (builtin_tok) {
        switch (*builtin_tok) {
        case syntax::builtin_t::PANIC:
        case syntax::builtin_t::TRAP:  {
            auto* trap_fn{
                llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), llvm::Intrinsic::trap)};
            builder_.CreateCall(trap_fn, {});
            return nullptr;
        }
        case syntax::builtin_t::TEST_FUNCTIONS: return emit_test_table();
        case syntax::builtin_t::RETURN_ADDRESS: {
            // Overloaded on the code pointer it yields, which lives in the program address space
            const auto code_space{llvm_module_->getDataLayout().getProgramAddressSpace()};
            auto*      retaddr_fn{
                llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(),
                                                        llvm::Intrinsic::returnaddress,
                                                        {builder_.getPtrTy(code_space)})};
            auto* call_val{builder_.CreateCall(retaddr_fn, {builder_.getInt32(0)})};
            auto* target_ty{inst.type ? types_.translate(*inst.type) : nullptr};
            if (!target_ty) { target_ty = builder_.getIntPtrTy(llvm_module_->getDataLayout()); }
            return builder_.CreatePtrToInt(call_val, target_ty, "return_address");
        }
        case syntax::builtin_t::EXPECT: {
            if (inst.operands.empty()) { return builder_.getInt1(true); }
            auto* cond_val{lower_value(inst.operands[0])};
            if (!cond_val) { return builder_.getInt1(true); }
            cond_val = lower_truthiness(cond_val);

            auto* cont_bb{branch_to_failure(cond_val, "expect")};
            auto* failed_flag{get_or_create_test_failed_flag()};
            builder_.CreateStore(builder_.getInt1(true), failed_flag);
            emit_context_handler_call(inst, "expect_handler", 4UZ, 1UZ);
            builder_.CreateBr(cont_bb);

            builder_.SetInsertPoint(cont_bb);
            if (inst.result) { set_local(*inst.result, cond_val); }
            return cond_val;
        }
        case syntax::builtin_t::REQUIRE: {
            if (inst.operands.empty()) { return nullptr; }
            auto* cond_val{lower_value(inst.operands[0])};
            if (!cond_val) { return nullptr; }
            cond_val = lower_truthiness(cond_val);

            auto* cont_bb{branch_to_failure(cond_val, "require")};
            auto* failed_flag{get_or_create_test_failed_flag()};
            builder_.CreateStore(builder_.getInt1(true), failed_flag);
            emit_context_handler_call(inst, "require_handler", 4UZ, 1UZ);
            if (lowering_fn_ && lowering_fn_->get_attributes().testing) {
                builder_.CreateStore(builder_.getInt1(true), get_or_create_test_abort_flag());
                emit_testing_abort_return();
            } else {
                builder_.CreateRet(builder_.getInt1(false));
            }

            builder_.SetInsertPoint(cont_bb);
            return nullptr;
        }
        case syntax::builtin_t::ASSERT:
        case syntax::builtin_t::VERIFY: {
            const bool is_verify{*builtin_tok == syntax::builtin_t::VERIFY};
            if (inst.operands.empty()) { return nullptr; }
            auto* cond_val{lower_value(inst.operands[0])};
            if (!cond_val) { return nullptr; }
            cond_val = lower_truthiness(cond_val);

            auto* cont_bb{branch_to_failure(cond_val, is_verify ? "verify" : "assert")};
            if (is_verify) {
                std::string_view msg{"verification failed"};
                if (inst.operands.size() > 4) {
                    if (const auto s{inst.operands[4].literal_opt<std::string>(constants())}) {
                        msg = *s;
                    }
                }
                emit_lowered_panic(msg, inst);
                builder_.CreateUnreachable();
            } else {
                emit_context_handler_call(inst, "assert_handler", 4UZ, 1UZ);
                builder_.CreateBr(cont_bb);
            }

            builder_.SetInsertPoint(cont_bb);
            return nullptr;
        }
        case syntax::builtin_t::SKIP: {
            builder_.CreateStore(builder_.getInt1(true), get_or_create_test_skipped_flag());
            emit_context_handler_call(inst, "skip_handler", 0UZ, 1UZ);
            // A test returns right after; a `@[testing]` helper unwinds to it here
            if (lowering_fn_ && lowering_fn_->get_attributes().testing) {
                builder_.CreateStore(builder_.getInt1(true), get_or_create_test_abort_flag());
                emit_testing_abort_return();
                builder_.SetInsertPoint(llvm::BasicBlock::Create(
                    context_, "skip.after", builder_.GetInsertBlock()->getParent()));
            }
            return nullptr;
        }
        case syntax::builtin_t::SRC: {
            ASSERT(inst.type, "@src must carry its SourceLocation result type");
            ASSERT(inst.operands.size() >= 3, "@src expects [file, line, column] operands");
            auto* struct_ty{llvm::cast<llvm::StructType>(types_.translate(*inst.type))};
            auto* slice_ty{types_.translate_slice_type()};

            llvm::Value* file_slice{llvm::UndefValue::get(slice_ty)};
            if (const auto path{inst.operands[0].literal_opt<std::string>(constants())}) {
                auto* gstr{builder_.CreateGlobalString(*path, "src.file")};
                file_slice = builder_.CreateInsertValue(
                    file_slice, gstr, {static_cast<u32>(gir::SLICE_PTR_FIELD_INDEX)});
                file_slice =
                    builder_.CreateInsertValue(file_slice,
                                               usize_const(path->size()),
                                               {static_cast<u32>(gir::SLICE_LEN_FIELD_INDEX)});
            }

            auto* line_v{lower_value(inst.operands[1])};
            auto* col_v{lower_value(inst.operands[2])};

            llvm::Value* agg{llvm::UndefValue::get(struct_ty)};
            agg = builder_.CreateInsertValue(agg, file_slice, {0U});
            if (line_v) { agg = builder_.CreateInsertValue(agg, line_v, {1U}); }
            if (col_v) { agg = builder_.CreateInsertValue(agg, col_v, {2U}); }
            return with_function(agg, struct_ty);
        }
        case syntax::builtin_t::TARGET_OS: {
            const llvm::Triple triple{llvm_module_->getTargetTriple()};
            return lower_string(std::string{triple.getOSName()}, inst.type, stdx::none);
        }
        case syntax::builtin_t::TARGET_ARCH: {
            const llvm::Triple triple{llvm_module_->getTargetTriple()};
            return lower_string(std::string{llvm::Triple::getArchTypeName(triple.getArch())},
                                inst.type,
                                stdx::none);
        }
        case syntax::builtin_t::TARGET_TRIPLE: {
            const llvm::Triple triple{llvm_module_->getTargetTriple()};
            return lower_string(triple.str(), inst.type, stdx::none);
        }

        // Memory operations
        case syntax::builtin_t::MEMCPY: {
            VERIFY(inst.operands.size() >= 3, "Arity mismatch not verified during resolution");
            auto* dest{lower_value(inst.operands[0])};
            auto* src{lower_value(inst.operands[1])};
            auto* len{lower_value(inst.operands[2])};
            if (dest && src && len) {
                builder_.CreateMemCpy(dest, llvm::MaybeAlign(), src, llvm::MaybeAlign(), len);
            }
            return nullptr;
        }
        case syntax::builtin_t::MEMSET: {
            VERIFY(inst.operands.size() >= 3, "Arity mismatch not verified during resolution");
            auto* dest{lower_value(inst.operands[0])};
            auto* val{lower_value(inst.operands[1])};
            auto* len{lower_value(inst.operands[2])};
            if (dest && val && len) { builder_.CreateMemSet(dest, val, len, llvm::MaybeAlign()); }
            return nullptr;
        }
        case syntax::builtin_t::MEMMOVE: {
            VERIFY(inst.operands.size() >= 3, "Arity mismatch not verified during resolution");
            auto* dest{lower_value(inst.operands[0])};
            auto* src{lower_value(inst.operands[1])};
            auto* len{lower_value(inst.operands[2])};
            if (dest && src && len) {
                builder_.CreateMemMove(dest, llvm::MaybeAlign(), src, llvm::MaybeAlign(), len);
            }
            return nullptr;
        }

        // C Varargs
        case syntax::builtin_t::C_VA_START: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* list{lower_value(inst.operands[0])}) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::vastart, {list->getType()})};
                builder_.CreateCall(fn, {list});
            }
            return nullptr;
        }
        case syntax::builtin_t::C_VA_COPY: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* dest{lower_value(inst.operands[0])};
            auto* src{lower_value(inst.operands[1])};
            if (dest && src) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::vacopy, {dest->getType()})};
                builder_.CreateCall(fn, {dest, src});
            }
            return nullptr;
        }
        case syntax::builtin_t::C_VA_END: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* list{lower_value(inst.operands[0])}) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::vaend, {list->getType()})};
                builder_.CreateCall(fn, {list});
            }
            return nullptr;
        }
        case syntax::builtin_t::C_VA_ARG: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* list{lower_value(inst.operands[0])}; list && inst.type) {
                if (auto* ty{types_.translate(*inst.type)}) { return emit_va_arg(list, ty); }
            }
            return nullptr;
        }

        // Masked and indexed memory operations, each lane aligned as its own type
        case syntax::builtin_t::MASKED_LOAD:
        case syntax::builtin_t::GATHER:      {
            VERIFY(inst.operands.size() == 3 && inst.type, "Arity verified during resolution");
            auto*      ptr{lower_value(inst.operands[0])};
            auto*      mask{lower_value(inst.operands[1])};
            auto*      passthru{lower_value(inst.operands[2], inst.type)};
            auto*      vec_ty{types_.translate(*inst.type)};
            const auto align{lane_align(*inst.type)};
            if (*builtin_tok == syntax::builtin_t::GATHER) {
                return builder_.CreateMaskedGather(vec_ty, ptr, align, mask, passthru, "gather");
            }
            // Every lane picked is a plain load, even where nothing folds the mask away (`-O0`)
            if (is_all_lanes(mask)) {
                return builder_.CreateAlignedLoad(vec_ty, ptr, align, "load");
            }
            return builder_.CreateMaskedLoad(vec_ty, ptr, align, mask, passthru, "masked.load");
        }
        case syntax::builtin_t::MASKED_STORE:
        case syntax::builtin_t::SCATTER:      {
            VERIFY(inst.operands.size() == 3, "Arity verified during resolution");
            const bool is_scatter{*builtin_tok == syntax::builtin_t::SCATTER};
            auto*      stored{lower_value(inst.operands[is_scatter ? 0 : 1])};
            auto*      ptr{lower_value(inst.operands[is_scatter ? 1 : 0])};
            auto*      mask{lower_value(inst.operands[2])};
            VERIFY(inst.operands[is_scatter ? 0 : 1].type, "A stored vector has a type");
            const auto align{lane_align(*inst.operands[is_scatter ? 0 : 1].type)};
            if (is_scatter) {
                builder_.CreateMaskedScatter(stored, ptr, align, mask);
            } else if (is_all_lanes(mask)) {
                builder_.CreateAlignedStore(stored, ptr, align);
            } else {
                builder_.CreateMaskedStore(stored, ptr, align, mask);
            }
            return nullptr;
        }

        case syntax::builtin_t::CLZ: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* val{lower_value(inst.operands[0])}) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::ctlz, {val->getType()})};
                auto* res{builder_.CreateCall(fn, {val, builder_.getInt1(false)})};
                return fixup_bit_count_result(res, inst.type);
            }
            return nullptr;
        }
        case syntax::builtin_t::CTZ: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* val{lower_value(inst.operands[0])}) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::cttz, {val->getType()})};
                auto* res{builder_.CreateCall(fn, {val, builder_.getInt1(false)})};
                return fixup_bit_count_result(res, inst.type);
            }
            return nullptr;
        }
        case syntax::builtin_t::POP_COUNT: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* val{lower_value(inst.operands[0])}) {
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), llvm::Intrinsic::ctpop, {val->getType()})};
                auto* res{builder_.CreateCall(fn, {val})};
                return fixup_bit_count_result(res, inst.type);
            }
            return nullptr;
        }

        case syntax::builtin_t::BYTE_SWAP: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            auto* val{lower_value(inst.operands[0])};
            if (!val) { return nullptr; }
            return emit_byte_swap(val);
        }

        case syntax::builtin_t::BIT_REVERSE: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            auto* val{lower_value(inst.operands[0])};
            if (!val) { return nullptr; }
            auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                llvm_module_.get(), llvm::Intrinsic::bitreverse, {val->getType()})};
            return builder_.CreateCall(fn, {val});
        }

        // Fused multiply add
        case syntax::builtin_t::MUL_ADD: {
            VERIFY(inst.operands.size() >= 3, "Arity mismatch not verified during resolution");
            const usize base_idx{inst.operands.size() >= 4 ? 1U : 0U};
            auto*       a{lower_value(inst.operands[base_idx])};
            auto*       b{lower_value(inst.operands[base_idx + 1])};
            auto*       c{lower_value(inst.operands[base_idx + 2])};
            if (a && b && c) {
                if (a->getType()->isFPOrFPVectorTy()) {
                    auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                        llvm_module_.get(), llvm::Intrinsic::fmuladd, {a->getType()})};
                    return builder_.CreateCall(fn, {a, b, c});
                }
                auto* mul{builder_.CreateMul(a, b, "mul")};
                return builder_.CreateAdd(mul, c, "add");
            }
            return nullptr;
        }

        case syntax::builtin_t::SQRT:
        case syntax::builtin_t::SIN:
        case syntax::builtin_t::COS:
        case syntax::builtin_t::TAN:
        case syntax::builtin_t::EXP:
        case syntax::builtin_t::EXP2:
        case syntax::builtin_t::LOG:
        case syntax::builtin_t::LOG2:
        case syntax::builtin_t::LOG10:
        case syntax::builtin_t::FLOOR:
        case syntax::builtin_t::CEIL:
        case syntax::builtin_t::TRUNC: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            auto* operand{lower_value(inst.operands[0])};
            if (!operand || !operand->getType()->isFPOrFPVectorTy()) { return nullptr; }
            return emit_math_call(*gir::semantics::math_function_of(*builtin_tok), operand);
        }

        case syntax::builtin_t::ABS: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            if (auto* val{lower_value(inst.operands[0])}) {
                if (val->getType()->isFPOrFPVectorTy()) {
                    auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                        llvm_module_.get(), llvm::Intrinsic::fabs, {val->getType()})};
                    return builder_.CreateCall(fn, {val});
                }
                if (val->getType()->isIntOrIntVectorTy()) {
                    if (inst.is_checked) {
                        const auto width{val->getType()->getScalarSizeInBits()};
                        auto*      int_min{llvm::ConstantInt::get(
                            val->getType(), llvm::APInt::getSignedMinValue(width))};
                        emit_arith_guard(builder_.CreateICmpEQ(val, int_min),
                                         "signed absolute value overflow",
                                         inst);
                    }
                    auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                        llvm_module_.get(), llvm::Intrinsic::abs, {val->getType()})};
                    return builder_.CreateCall(fn, {val, builder_.getInt1(false)});
                }
            }
            return nullptr;
        }

        case syntax::builtin_t::FIELD_PARENT_PTR: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* field_ptr{lower_value(inst.operands[0])};
            if (!field_ptr || !inst.type) { return nullptr; }
            const auto ptr_data{inst.type->get_data().as_opt<types::pointer>()};
            if (!ptr_data) { return nullptr; }
            const auto parent{ptr_data->underlying.get_data().as_opt<types::struct_t>()};
            if (!parent || parent->is_bit_packed()) { return nullptr; }

            auto* idx_val{lower_value(inst.operands[1])};
            auto* idx_const{llvm::dyn_cast_or_null<llvm::ConstantInt>(idx_val)};
            if (!idx_const) { return nullptr; }
            const auto offset{gir::struct_field_offset(
                *parent, idx_const->getZExtValue(), types_.target_layout())};

            auto* field_int{builder_.CreatePtrToInt(field_ptr, types_.get_usize_ty(), "fpp.i")};
            auto* parent_int{builder_.CreateSub(field_int, usize_const(offset), "fpp.base")};
            return builder_.CreateIntToPtr(parent_int, types_.get_ptr_ty(), "fpp.p");
        }

        case syntax::builtin_t::MIN:
        case syntax::builtin_t::MAX: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* a{lower_value(inst.operands[0])};
            auto* b{lower_value(inst.operands[1])};
            if (!a || !b) { return nullptr; }
            const bool is_max{*builtin_tok == syntax::builtin_t::MAX};
            const bool is_signed{inst.type &&
                                 types::is_signed_integer(types::lane_type_of(*inst.type))};
            if (a->getType()->isFPOrFPVectorTy()) {
                // IEEE minimumNumber/maximumNumber, spelled out so every float type lowers on
                // every target: a NaN loses, and equal zeros are ordered by sign (-0 < +0)
                auto* a_nan{builder_.CreateFCmpUNO(a, a)};
                auto* b_nan{builder_.CreateFCmpUNO(b, b)};
                auto* a_wins{is_max ? builder_.CreateFCmpOGT(a, b) : builder_.CreateFCmpOLT(a, b)};
                auto* equal{builder_.CreateFCmpOEQ(a, b)};
                auto* bits_ty{a->getType()->getWithNewType(
                    builder_.getIntNTy(a->getType()->getScalarSizeInBits()))};
                auto* a_negative{builder_.CreateICmpSLT(builder_.CreateBitCast(a, bits_ty),
                                                        llvm::ConstantInt::get(bits_ty, 0))};
                auto* zero_pick{builder_.CreateSelect(
                    is_max ? builder_.CreateNot(a_negative) : a_negative, a, b)};
                auto* ordered{
                    builder_.CreateSelect(a_wins, a, builder_.CreateSelect(equal, zero_pick, b))};
                return builder_.CreateSelect(a_nan, b, builder_.CreateSelect(b_nan, a, ordered));
            }
            auto  id{is_max ? (is_signed ? llvm::Intrinsic::smax : llvm::Intrinsic::umax)
                            : (is_signed ? llvm::Intrinsic::smin : llvm::Intrinsic::umin)};
            auto* fn{
                llvm::Intrinsic::getOrInsertDeclaration(llvm_module_.get(), id, {a->getType()})};
            return builder_.CreateCall(fn, {a, b});
        }

        case syntax::builtin_t::DIV_TRUNC:
        case syntax::builtin_t::REM:       {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* a{lower_value(inst.operands[0])};
            auto* b{lower_value(inst.operands[1])};
            if (!a || !b) { return nullptr; }
            const bool is_signed{inst.type &&
                                 types::is_signed_integer(types::lane_type_of(*inst.type))};
            if (inst.is_checked) { emit_division_guards(inst, a, b, is_signed); }
            const bool is_rem{*builtin_tok == syntax::builtin_t::REM};
            if (is_rem) {
                return is_signed ? builder_.CreateSRem(a, b) : builder_.CreateURem(a, b);
            }
            return is_signed ? builder_.CreateSDiv(a, b) : builder_.CreateUDiv(a, b);
        }

        case syntax::builtin_t::DIV_EXACT: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* a{lower_value(inst.operands[0])};
            auto* b{lower_value(inst.operands[1])};
            if (!a || !b) { return nullptr; }
            const bool is_signed{inst.type &&
                                 types::is_signed_integer(types::lane_type_of(*inst.type))};
            if (inst.is_checked) {
                emit_division_guards(inst, a, b, is_signed);
                auto* r{is_signed ? builder_.CreateSRem(a, b) : builder_.CreateURem(a, b)};
                emit_arith_guard(builder_.CreateICmpNE(r, llvm::ConstantInt::get(a->getType(), 0)),
                                 "exact division produced a remainder",
                                 inst);
            }
            // Unchecked, a remainder makes the quotient poison
            return is_signed ? builder_.CreateExactSDiv(a, b) : builder_.CreateExactUDiv(a, b);
        }

        case syntax::builtin_t::DIV_FLOOR:
        case syntax::builtin_t::MOD:       {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* a{lower_value(inst.operands[0])};
            auto* b{lower_value(inst.operands[1])};
            if (!a || !b) { return nullptr; }
            const bool is_signed{inst.type &&
                                 types::is_signed_integer(types::lane_type_of(*inst.type))};
            if (inst.is_checked) { emit_division_guards(inst, a, b, is_signed); }
            const bool is_mod{*builtin_tok == syntax::builtin_t::MOD};
            if (!is_signed) {
                return is_mod ? builder_.CreateURem(a, b) : builder_.CreateUDiv(a, b);
            }
            auto* zero{llvm::ConstantInt::get(a->getType(), 0)};
            if (is_mod) {
                // r = a %s b; ((r != 0) && ((r < 0) != (b < 0))) ? r + b : r
                auto* r{builder_.CreateSRem(a, b)};
                auto* r_nonzero{builder_.CreateICmpNE(r, zero)};
                auto* signs_differ{builder_.CreateICmpNE(builder_.CreateICmpSLT(r, zero),
                                                         builder_.CreateICmpSLT(b, zero))};
                auto* adjust{builder_.CreateAnd(r_nonzero, signs_differ)};
                return builder_.CreateSelect(adjust, builder_.CreateAdd(r, b), r);
            }
            // q = a /s b; ((a %s b != 0) && ((a < 0) != (b < 0))) ? q - 1 : q
            auto* q{builder_.CreateSDiv(a, b)};
            auto* r{builder_.CreateSRem(a, b)};
            auto* r_nonzero{builder_.CreateICmpNE(r, zero)};
            auto* signs_differ{builder_.CreateICmpNE(builder_.CreateICmpSLT(a, zero),
                                                     builder_.CreateICmpSLT(b, zero))};
            auto* adjust{builder_.CreateAnd(r_nonzero, signs_differ)};
            return builder_.CreateSelect(
                adjust, builder_.CreateSub(q, llvm::ConstantInt::get(a->getType(), 1)), q);
        }

        case syntax::builtin_t::ADD_WITH_OVERFLOW:
        case syntax::builtin_t::SUB_WITH_OVERFLOW:
        case syntax::builtin_t::MUL_WITH_OVERFLOW:
        case syntax::builtin_t::SHL_WITH_OVERFLOW: {
            VERIFY(inst.operands.size() >= 3, "Arity mismatch not verified during resolution");
            auto* a{lower_value(inst.operands[0])};
            auto* b{lower_value(inst.operands[1])};
            auto* out_ptr{lower_value(inst.operands[2])};
            if (!a || !b || !out_ptr) { return nullptr; }
            const bool is_signed{
                inst.operands[0].type &&
                types::is_signed_integer(types::lane_type_of(*inst.operands[0].type))};

            llvm::Value* result{nullptr};
            llvm::Value* overflow{nullptr};
            if (*builtin_tok == syntax::builtin_t::SHL_WITH_OVERFLOW) {
                // The count keeps its own type. Shifting every bit out leaves 0, which overflowed
                // unless the value already was 0
                const bool count_signed{
                    inst.operands[1].type &&
                    types::is_signed_integer(types::lane_type_of(*inst.operands[1].type))};
                b = fit_shift_amount(a, b, count_signed);
                auto* zero{llvm::ConstantInt::get(a->getType(), 0)};
                auto* in_range{builder_.CreateICmpULT(
                    b, llvm::ConstantInt::get(a->getType(), a->getType()->getScalarSizeInBits()))};
                auto* amount{builder_.CreateSelect(in_range, b, zero)};
                auto* shifted{builder_.CreateShl(a, amount)};
                auto* back{is_signed ? builder_.CreateAShr(shifted, amount)
                                     : builder_.CreateLShr(shifted, amount)};
                result   = builder_.CreateSelect(in_range, shifted, zero);
                overflow = builder_.CreateSelect(
                    in_range, builder_.CreateICmpNE(back, a), builder_.CreateICmpNE(a, zero));
            } else if (a->getType()->isVectorTy()) {
                std::tie(result, overflow) = emit_vector_overflow(*builtin_tok, a, b, is_signed);
            } else {
                llvm::Intrinsic::ID id{};
                switch (*builtin_tok) {
                case syntax::builtin_t::ADD_WITH_OVERFLOW:
                    id = is_signed ? llvm::Intrinsic::sadd_with_overflow
                                   : llvm::Intrinsic::uadd_with_overflow;
                    break;
                case syntax::builtin_t::SUB_WITH_OVERFLOW:
                    id = is_signed ? llvm::Intrinsic::ssub_with_overflow
                                   : llvm::Intrinsic::usub_with_overflow;
                    break;
                default:
                    id = is_signed ? llvm::Intrinsic::smul_with_overflow
                                   : llvm::Intrinsic::umul_with_overflow;
                    break;
                }
                auto* fn{llvm::Intrinsic::getOrInsertDeclaration(
                    llvm_module_.get(), id, {a->getType()})};
                auto* pair{builder_.CreateCall(fn, {a, b})};
                result   = builder_.CreateExtractValue(pair, {0U});
                overflow = builder_.CreateExtractValue(pair, {1U});
            }
            builder_.CreateStore(result, out_ptr);
            return overflow;
        }

        case syntax::builtin_t::ATOMIC_LOAD: {
            VERIFY(!inst.operands.empty(), "Arity mismatch not verified during resolution");
            auto* ptr{lower_value(inst.operands[0])};
            if (!ptr || !inst.type) { return nullptr; }
            auto* type{types_.translate(*inst.type)};
            auto* load{builder_.CreateLoad(type, ptr)};
            // Naturally aligned like `atomicrmw`/`cmpxchg`, even where the ABI aligns less
            // (`u64` on i686 Linux), so it stays an instruction rather than a libcall
            load->setAlignment(natural_atomic_align(*llvm_module_, type));
            load->setAtomic(to_llvm_ordering(inst.atomic_order.value_or(0)));
            return load;
        }
        case syntax::builtin_t::ATOMIC_STORE: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* ptr{lower_value(inst.operands[0])};
            auto* val{lower_value(inst.operands[1])};
            if (!ptr || !val) { return nullptr; }
            auto* store{builder_.CreateStore(val, ptr)};
            store->setAlignment(natural_atomic_align(*llvm_module_, val->getType()));
            store->setAtomic(to_llvm_ordering(inst.atomic_order.value_or(0)));
            return nullptr;
        }
        case syntax::builtin_t::ATOMIC_RMW: {
            VERIFY(inst.operands.size() >= 2, "Arity mismatch not verified during resolution");
            auto* ptr{lower_value(inst.operands[0])};
            auto* val{lower_value(inst.operands[1])};
            if (!ptr || !val) { return nullptr; }
            return builder_.CreateAtomicRMW(to_llvm_rmw_op(inst.atomic_op.value_or(0)),
                                            ptr,
                                            val,
                                            llvm::MaybeAlign(),
                                            to_llvm_ordering(inst.atomic_order.value_or(0)));
        }
        case syntax::builtin_t::CMPXCHG_WEAK:
        case syntax::builtin_t::CMPXCHG_STRONG: {
            VERIFY(inst.operands.size() >= 4, "Arity mismatch not verified during resolution");
            auto* ptr{lower_value(inst.operands[0])};
            auto* expected{lower_value(inst.operands[1])};
            auto* new_val{lower_value(inst.operands[2])};
            auto* out_ptr{lower_value(inst.operands[3])};
            if (!ptr || !expected || !new_val || !out_ptr) { return nullptr; }
            auto* cmpxchg{
                builder_.CreateAtomicCmpXchg(ptr,
                                             expected,
                                             new_val,
                                             llvm::MaybeAlign(),
                                             to_llvm_ordering(inst.atomic_order.value_or(0)),
                                             to_llvm_ordering(inst.atomic_fail_order.value_or(0)))};
            cmpxchg->setWeak(*builtin_tok == syntax::builtin_t::CMPXCHG_WEAK);
            auto* cx_result{builder_.CreateExtractValue(cmpxchg, {0U})};
            auto* success{builder_.CreateExtractValue(cmpxchg, {1U})};
            builder_.CreateStore(cx_result, out_ptr);
            return success;
        }
        case syntax::builtin_t::FENCE: {
            builder_.CreateFence(to_llvm_ordering(inst.atomic_order.value_or(0)));
            return nullptr;
        }

        default: break;
        }
    }
    return emit_call(inst);
}

auto llvm_lowering::emit_inline_asm(const gir::instruction& inst) -> llvm::Value* {
    PROFILE_FUNCTION();
    ASSERT(inst.asm_info, "INLINE_ASM instruction requires asm_info");
    const auto& info{*inst.asm_info};

    // Input operands become the asm call's arguments, in listed order.
    std::vector<llvm::Value*> args;
    std::vector<llvm::Type*>  param_tys;
    args.reserve(inst.operands.size());
    param_tys.reserve(inst.operands.size());
    for (const auto& op : inst.operands) {
        auto* val{lower_value(op)};
        ASSERT(val, "inline asm input operand lowered to null");
        args.emplace_back(val);
        param_tys.emplace_back(val->getType());
    }

    // One result per bound output operand, or a single result for the `_` result slot.
    std::vector<llvm::Type*> result_tys;
    if (info.has_result_slot) {
        ASSERT(inst.type, "inline asm result slot requires a result type");
        result_tys.emplace_back(types_.translate(*inst.type));
    } else {
        for (const auto& addr : info.output_addrs) {
            ASSERT(addr.type, "inline asm output operand requires a type");
            result_tys.emplace_back(types_.translate(*addr.type));
        }
    }

    llvm::Type* ret_ty{nullptr};
    if (result_tys.empty()) {
        ret_ty = types_.get_void_ty();
    } else if (result_tys.size() == 1) {
        ret_ty = result_tys.front();
    } else {
        ret_ty = llvm::StructType::get(context_, result_tys);
    }

    auto*      fn_ty{llvm::FunctionType::get(ret_ty, param_tys, false)};
    const bool has_side_effects{info.is_volatile || result_tys.empty()};
    const auto dialect{info.intel_dialect ? llvm::InlineAsm::AD_Intel : llvm::InlineAsm::AD_ATT};

    auto* inline_asm{llvm::InlineAsm::get(
        fn_ty, info.tmpl, info.constraints, has_side_effects, info.align_stack, dialect, false)};

    auto* call{builder_.CreateCall(fn_ty, inline_asm, args)};
    call->addFnAttr(llvm::Attribute::NoUnwind);
    // Assembler errors report this cookie back, so they can name the `asm` block's location
    if (inst.location) {
        const auto cookie{(static_cast<u64>(inst.location->line) << 32U) |
                          static_cast<u32>(inst.location->column)};
        call->setMetadata(
            "srcloc",
            llvm::MDNode::get(context_, llvm::ConstantAsMetadata::get(builder_.getInt64(cookie))));
    }
    if (info.is_noreturn) { call->setDoesNotReturn(); }

    // Store each bound output back through its target address.
    if (!info.has_result_slot && !info.output_addrs.empty()) {
        if (info.output_addrs.size() == 1) {
            builder_.CreateStore(call, lower_value(info.output_addrs.front()));
        } else {
            for (u32 i{0}; i < info.output_addrs.size(); ++i) {
                auto* field{builder_.CreateExtractValue(call, i)};
                builder_.CreateStore(field, lower_value(info.output_addrs[i]));
            }
        }
    }

    return info.has_result_slot ? call : nullptr;
}

auto llvm_lowering::place_call_result(const gir::instruction& inst, llvm::Value* result) -> void {
    auto* call{llvm::dyn_cast_or_null<llvm::CallInst>(result)};
    if (!call || call->getType()->isVoidTy()) { return; }
    auto* slot{lower_value(*inst.destination)};
    builder_.CreateStore(call, slot);
    placed_.calls.insert_or_assign(call, slot);
}

auto llvm_lowering::emit_ret(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    // A typed `ret` with nothing to return gives what the result slot holds
    if (const auto slot{lowering_fn_ ? lowering_fn_->get_result_slot() : stdx::none};
        slot && inst.operands.empty() && inst.type &&
        inst.type->get_kind() != types::type_kind::VOID_) {
        auto* fn{builder_.GetInsertBlock()->getParent()};
        builder_.CreateRet(
            builder_.CreateLoad(fn->getReturnType(), *get_local_opt(*slot), "result"));
        return;
    }
    if (inst.operands.empty() || (inst.type && inst.type->get_kind() == types::type_kind::VOID_)) {
        builder_.CreateRetVoid();
        return;
    }

    auto* val{lower_value(inst.operands[0])};
    if (!val || val->getType()->isVoidTy()) {
        builder_.CreateRetVoid();
        return;
    }

    auto* fn{builder_.GetInsertBlock() ? builder_.GetInsertBlock()->getParent() : nullptr};
    auto* ret_ty{fn ? fn->getReturnType()
                    : (inst.type ? types_.translate(*inst.type) : val->getType())};

    if (val->getType() != ret_ty) {
        if (val->getType()->isPointerTy() && !ret_ty->isPointerTy()) {
            val = builder_.CreateLoad(ret_ty, val, "retval");
        } else if (val->getType()->isIntegerTy() && ret_ty->isIntegerTy()) {
            val = builder_.CreateIntCast(val, ret_ty, is_signed_type(constants(), inst));
        }
    }

    builder_.CreateRet(val);
}

auto llvm_lowering::emit_goto(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    ASSERT(inst.target_segment, "GOTO instruction requires a target segment");
    const auto it{segment_blocks_.find(*inst.target_segment)};
    ASSERT(it != segment_blocks_.end(), "Target segment block not found");
    builder_.CreateBr(it->second);
}

auto llvm_lowering::emit_cond_goto(const gir::instruction& inst) -> void {
    PROFILE_FUNCTION();
    ASSERT(inst.true_segment && inst.false_segment,
           "COND_GOTO requires true and false target segments");
    ASSERT(!inst.operands.empty(), "COND_GOTO requires condition operand");

    auto*      cond_val{lower_value(inst.operands[0])};
    const auto true_it{segment_blocks_.find(*inst.true_segment)};
    const auto false_it{segment_blocks_.find(*inst.false_segment)};
    ASSERT(true_it != segment_blocks_.end() && false_it != segment_blocks_.end(),
           "COND_GOTO branch target blocks not found");
    auto*           branch{builder_.CreateCondBr(cond_val, true_it->second, false_it->second)};
    llvm::MDBuilder md{context_};
    if (inst.branch_weights) {
        const auto [on_true, on_false]{*inst.branch_weights};
        branch->setMetadata(llvm::LLVMContext::MD_prof, md.createBranchWeights(on_true, on_false));
    }
    if (inst.unpredictable) {
        branch->setMetadata(llvm::LLVMContext::MD_unpredictable, md.createUnpredictable());
    }
}

auto llvm_lowering::emit_unreachable() -> void { builder_.CreateUnreachable(); }

} // namespace ghoti::codegen
