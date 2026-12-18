#pragma once

#include <algorithm>
#include <array>
#include <initializer_list>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/assert.hh>
#include <stdx/enum.hh>
#include <stdx/fixed/enum_map.hh>
#include <stdx/hash.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "compiler/arena.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/valid_range.hh"
#include "support/diagnostic.hh"

namespace ghoti::gir {

enum class instruction_kind : u8 {
    // Memory
    ALLOCA,
    LOAD,
    STORE,
    GET_ELEMENT_PTR,
    ADDRESS_OF,
    DEREF,
    GLOBAL_ADDR,

    // Tagged unions, each through the union's address in operand 0
    UNION_TAG,         // the active variant's index, as an integer of the result type
    SET_UNION_TAG,     // makes `variant` the active one
    UNION_PAYLOAD_PTR, // where `variant`'s payload lies

    // Binary arithmetic & bitwise
    ADD,
    SUB,
    MUL,
    DIV,
    MOD,
    AND,
    OR,
    XOR,
    SHL,
    SHR,

    // Unary
    NEG,
    NOT,
    BITNOT,

    // Comparisons
    EQ,
    NE,
    LT,
    LE,
    GT,
    GE,

    // Casts and conversions
    WIDEN_CAST,
    INT_CAST,
    TRUNC_CAST,
    BIT_CAST,
    PTR_CAST,
    INT_FROM_PTR,
    PTR_FROM_INT,

    // `{ctx, code}` for an erased `fn(...)`; `callee_name` is the code, else a thin-fn trampoline
    MAKE_CALLABLE,

    // Vectors
    SPLAT,        // every lane is operand 0
    EXTRACT_LANE, // lane operand 1 of vector operand 0
    INSERT_LANE,  // vector operand 0 with lane operand 1 set to operand 2
    REPACK,       // `[N]T` <-> `@Vector(N, T)` by value
    SHUFFLE,      // lanes of operands 0 and 1 picked by the mask in the remaining operands
    SELECT,       // per lane, operand 0 ? operand 1 : operand 2
    REDUCE,       // operand 0's lanes folded by `lane_op` (a `builtin.ReduceOp`)

    // Calls
    CALL,
    BUILTIN_CALL,
    INLINE_ASM,

    // Constants
    CONSTANT,

    // Terminators
    RET,
    GOTO,
    COND_GOTO,
    UNREACHABLE,
    // Returns operand 0 until resumed at `true_segment` or cancelled at `false_segment`; split only
    SUSPEND,
};

[[nodiscard]] auto instruction_kind_name(instruction_kind kind) noexcept -> std::string_view;

[[nodiscard]] constexpr auto is_terminator(instruction_kind kind) noexcept -> bool {
    switch (kind) {
    case instruction_kind::RET:
    case instruction_kind::GOTO:
    case instruction_kind::COND_GOTO:
    case instruction_kind::UNREACHABLE:
    case instruction_kind::SUSPEND:     return true;
    default:                            return false;
    }
}

enum class linkage : u8 {
    INTERNAL,
    PUBLIC,
    EXPORT,
    EXTERN,
};

enum class local_kind : u8 {
    TEMPORARY,
    PARAMETER,
    ALLOCA,
    GLOBAL,
    // The function's result slot, which `ret` with no operand returns
    RESULT,
};

enum class reduce_op : u8 { // Mirrors `builtin.ReduceOp`
    ADD,
    MUL,
    AND,
    OR,
    XOR,
    MIN,
    MAX,
};

class local_id {
  public:
    constexpr local_id() noexcept = default;
    constexpr local_id(usize index, local_kind kind) noexcept : index_{index}, kind_{kind} {}

    [[nodiscard]] static constexpr auto make_temp(usize index) noexcept -> local_id {
        return local_id{index, local_kind::TEMPORARY};
    }

    [[nodiscard]] static constexpr auto make_param(usize index) noexcept -> local_id {
        return local_id{index, local_kind::PARAMETER};
    }

    [[nodiscard]] static constexpr auto make_alloca(usize index) noexcept -> local_id {
        return local_id{index, local_kind::ALLOCA};
    }

    [[nodiscard]] static constexpr auto make_global(usize index) noexcept -> local_id {
        return local_id{index, local_kind::GLOBAL};
    }

    [[nodiscard]] static constexpr auto make_result(usize index) noexcept -> local_id {
        return local_id{index, local_kind::RESULT};
    }

    [[nodiscard]] constexpr auto get_index() const noexcept -> usize { return index_; }
    [[nodiscard]] constexpr auto get_kind() const noexcept -> local_kind { return kind_; }

    [[nodiscard]] constexpr auto is_temp() const noexcept -> bool {
        return kind_ == local_kind::TEMPORARY;
    }
    [[nodiscard]] constexpr auto is_param() const noexcept -> bool {
        return kind_ == local_kind::PARAMETER;
    }
    [[nodiscard]] constexpr auto is_alloca() const noexcept -> bool {
        return kind_ == local_kind::ALLOCA;
    }
    [[nodiscard]] constexpr auto is_global() const noexcept -> bool {
        return kind_ == local_kind::GLOBAL;
    }
    [[nodiscard]] constexpr auto is_result() const noexcept -> bool {
        return kind_ == local_kind::RESULT;
    }

    [[nodiscard]] constexpr auto operator==(const local_id&) const noexcept -> bool = default;

  private:
    usize      index_{0};
    local_kind kind_{local_kind::TEMPORARY};
};

using void_val      = ip::void_value;
using undefined_val = ip::undefined_value;
using zero_val      = ip::zero_value;
using nullptr_val   = ip::nullptr_value;

// A local, or a constant the compilation's intern pool holds
struct value {
    using data_t = stdx::variant<local_id, ip::index>;

    data_t                    data{local_id{}};
    stdx::option<sema::type&> type{stdx::none};

    constexpr value() noexcept = default;
    constexpr explicit value(data_t val, stdx::option<sema::type&> t = stdx::none)
        : data{val}, type{t} {}

    // `payload` interned as a constant of type `t`. A float is rounded into `t`'s format first
    [[nodiscard]] static auto constant(ip::pool&                 pool,
                                       ip::value_data            payload,
                                       stdx::option<sema::type&> t = stdx::none) -> value;
    // The type `denoted` used as a value, or the `type` operand that names no type
    [[nodiscard]] static auto type_constant(ip::pool&                 pool,
                                            stdx::option<sema::type&> denoted,
                                            stdx::option<sema::type&> t = stdx::none) -> value;
    // This operand as a `t`: a local is just relabeled, a constant interned again as a `t`
    [[nodiscard]] auto retyped(ip::pool& pool, stdx::option<sema::type&> t) const -> value;

    // A constant's payload is read through the pool with `literal_opt`, never through these
    template <typename T> [[nodiscard]] constexpr auto is() const noexcept -> bool {
        return data.is<T>();
    }
    template <typename T> [[nodiscard]] constexpr auto as_opt() const noexcept {
        return data.template as_opt<T>();
    }
    template <typename T> [[nodiscard]] constexpr auto as() const noexcept -> T {
        return data.template as<T>();
    }

    [[nodiscard]] constexpr auto is_local() const noexcept -> bool { return data.is<local_id>(); }
    [[nodiscard]] constexpr auto is_constant() const noexcept -> bool {
        return data.is<ip::index>();
    }
    [[nodiscard]] constexpr auto local() const noexcept -> local_id { return data.as<local_id>(); }
    [[nodiscard]] constexpr auto constant_index() const noexcept -> ip::index {
        return data.as<ip::index>();
    }

    // The constant's payload when it is a `T`, none for a local or another kind of constant
    template <typename T>
    [[nodiscard]] auto literal_opt(const ip::pool& pool) const -> stdx::option<const T&> {
        if (!is_constant() || pool.is_type(constant_index())) { return stdx::none; }
        return pool.value_at(constant_index()).data.template as_opt<T>();
    }
    template <typename T> [[nodiscard]] auto is_literal(const ip::pool& pool) const -> bool {
        return literal_opt<T>(pool).has_value();
    }
    // The type a `type` constant names, none for anything else
    [[nodiscard]] auto denoted_type_opt(const ip::pool& pool) const -> stdx::option<sema::type&> {
        if (!is_constant() || !pool.is_type(constant_index())) { return stdx::none; }
        return pool.type_at(constant_index());
    }
    // Whether this is a `type` constant, including one that names no type
    [[nodiscard]] auto is_type_constant(const ip::pool& pool) const -> bool {
        return denoted_type_opt(pool) || is_literal<ip::no_type_value>(pool);
    }

    [[nodiscard]] constexpr auto operator==(const value& other) const noexcept -> bool = default;
};

enum class segment_id : usize {};

// Rewrites ghoti's GCC-style `%N` operand placeholders into LLVM's `$N` form
[[nodiscard]] auto asm_template(std::string_view src) -> std::string;

struct inline_asm {
    std::string        tmpl;
    std::string        constraints;
    std::vector<value> output_addrs;
    bool               is_volatile{false};
    bool               is_noreturn{false};
    bool               align_stack{false};
    bool               intel_dialect{false};
    bool               has_result_slot{false};
};

// An instruction owns nothing: what it refers to lives in its function's arena
struct instruction {
    instruction_kind               kind{instruction_kind::UNREACHABLE};
    stdx::option<sema::type&>      type{stdx::none};
    stdx::option<local_id>         result{stdx::none};
    gsl::span<value>               operands{};
    stdx::option<segment_id>       target_segment{stdx::none};
    stdx::option<segment_id>       true_segment{stdx::none};
    stdx::option<segment_id>       false_segment{stdx::none};
    stdx::option<std::string_view> callee_name{stdx::none};
    // Where a `CALL` writes its result instead of yielding it, a slot of the call's type
    stdx::option<value>           destination{stdx::none};
    stdx::option<source_location> location{stdx::none};
    // The lexical block it is in, by its index among its function's blocks
    stdx::option<u32>               scope{stdx::none};
    stdx::option<const inline_asm&> asm_info{stdx::none};
    bool                            is_const{false};
    bool                            is_initializer{false};
    bool                            is_checked{false};
    bool                            is_saturating{false}; // `+| -| *| <<|` clamp instead of wrap
    // A load's or store's alignment where it's less than its type's
    stdx::option<sema::alignment> align{};
    bool                          explicit_volatile{false};

    stdx::option<u8> atomic_op{stdx::none};            // `@atomicRmw`'s op
    stdx::option<u8> atomic_order{stdx::none};         // `atomic_order` is the memory order
    stdx::option<u8> atomic_fail_order{stdx::none};    // `@cmpxchgWeak`/`Strong`'s failure order
    stdx::option<sema::alignment> alignment{};         // an `@[align(n)]` stack slot
    stdx::option<u8>              lane_op{stdx::none}; // `REDUCE`'s `builtin.ReduceOp`
    stdx::option<u32>             variant{stdx::none}; // a tagged union's variant, by index
    // What a `LOAD` of an `@[excludes(...)]` field may read
    stdx::option<const sema::valid_range&> valid{stdx::none};
    stdx::option<ast::call_modifier>       call_modifier{stdx::none}; // `@call(modifier, ...)`

    // A `@branchHint`ed `COND_GOTO`: relative weights of its true and false targets
    stdx::option<std::pair<u32, u32>> branch_weights{stdx::none};
    bool                              unpredictable{false};

    [[nodiscard]] auto is_terminator() const noexcept -> bool { return gir::is_terminator(kind); }
    [[nodiscard]] auto is_volatile() const noexcept -> bool {
        return explicit_volatile || (type && type->is_volatile()) ||
               (!operands.empty() && operands.front().type && operands.front().type->is_volatile());
    }
};

static_assert(std::is_trivially_destructible_v<instruction>,
              "An instruction is freed with its arena and never destroyed");

// An instruction's operands on their way into the arena: the few most have, or a call's many
class operand_draft {
  public:
    constexpr operand_draft() noexcept = default;
    operand_draft(std::initializer_list<value> few) {
        if (few.size() > few_.size()) {
            many_.assign(few);
            return;
        }
        std::ranges::copy(few, few_.begin());
        count_ = few.size();
    }
    operand_draft(std::vector<value> many) noexcept : many_{std::move(many)} {}

    [[nodiscard]] auto view() const noexcept -> gsl::span<const value> {
        return many_.empty() ? gsl::span<const value>{few_.data(), count_} : many_;
    }

  private:
    std::array<value, 3> few_{};
    usize                count_{0};
    std::vector<value>   many_;
};

// An instruction as a builder is handed it, owning what the emitted one keeps in the arena
struct instruction_draft {
    instruction_kind              kind{instruction_kind::UNREACHABLE};
    stdx::option<sema::type&>     type{stdx::none};
    stdx::option<local_id>        result{stdx::none};
    operand_draft                 operands{};
    stdx::option<segment_id>      target_segment{stdx::none};
    stdx::option<segment_id>      true_segment{stdx::none};
    stdx::option<segment_id>      false_segment{stdx::none};
    stdx::option<std::string>     callee_name{stdx::none};
    stdx::option<value>           destination{stdx::none};
    stdx::option<source_location> location{stdx::none};
    stdx::option<u32>             scope{stdx::none};
    stdx::option<inline_asm>      asm_info{stdx::none};
    bool                          is_const{false};
    bool                          is_initializer{false};
    bool                          is_checked{false};
    bool                          is_saturating{false};
    stdx::option<sema::alignment> align{};
    bool                          explicit_volatile{false};

    stdx::option<u8>              atomic_op{stdx::none};
    stdx::option<u8>              atomic_order{stdx::none};
    stdx::option<u8>              atomic_fail_order{stdx::none};
    stdx::option<sema::alignment> alignment{};
    stdx::option<u8>              lane_op{stdx::none};
    stdx::option<u32>             variant{stdx::none};

    // The emitted instruction, with what the draft owned copied into `arena`
    [[nodiscard]] auto settle(ghoti::arena& arena) const -> instruction;
};

} // namespace ghoti::gir

template <> struct ankerl::unordered_dense::hash<ghoti::gir::local_id> {
    using is_avalanching = void;
    using local_id       = ghoti::gir::local_id;
    [[nodiscard]] auto operator()(const local_id& id) const noexcept {
        return stdx::hasher{id.get_index()}.combine(id.get_kind()).finalize();
    }
};
