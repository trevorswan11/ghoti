#pragma once

#include <concepts>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/arena.hh>
#include <stdx/assert.hh>
#include <stdx/enum.hh>
#include <stdx/fixed/vector.hh>
#include <stdx/hash.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "compiler/arena.hh"
#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/type.hh"
#include "compiler/ip/index.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/instance_id.hh"
#include "compiler/sema/valid_range.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti::ip { class pool; } // namespace ghoti::ip

namespace ghoti::sema {

enum class type_kind : u8 {
    POISON,
    INT,
    ISIZE,
    USIZE,
    BOOL,
    F16,
    F32,
    F64,
    F80,
    F128,
    COMPTIME_INT,
    COMPTIME_FLOAT,
    ENUM_LITERAL,
    VOID_,
    UNDEFINED,
    NULLPTR,
    TYPE,
    SLICE,
    ARRAY,
    VECTOR,
    POINTER,
    REFERENCE,
    ENUM,
    STRUCT,
    UNION,
    INTERFACE,
    DYN,
    FUNCTION,
    CLOSURE,
    LABEL,
    MODULE,
    // A where-bounded type parameter while its generic's body is checked against the bounds
    STAND_IN,
    // `I(Name = T)` in an `impl` or `where` bound: an interface with associated types pinned
    BOUND,
    // A future's or generator's frame, laid out once its body is split
    FRAME,

    AUTO,
    OPAQUE,
    NORETURN,
};

[[nodiscard]] auto type_kind_display_name(type_kind kind) noexcept -> std::string_view;

class type;

// Spelled-out name of a type, honoring an INT type's width (`i32`, `u17`, ...).
[[nodiscard]] auto type_kind_display_name(const type& t) -> std::string;

[[nodiscard]] constexpr auto is_integer(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::INT:
    case type_kind::ISIZE:
    case type_kind::USIZE: return true;
    default:               return false;
    }
}

[[nodiscard]] auto is_signed_integer(const type& t) noexcept -> bool;
[[nodiscard]] auto is_unsigned_integer(const type& t) noexcept -> bool;

[[nodiscard]] constexpr auto is_float(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::F16:
    case type_kind::F32:
    case type_kind::F64:
    case type_kind::F80:
    case type_kind::F128: return true;
    default:              return false;
    }
}

[[nodiscard]] constexpr auto float_bits(type_kind kind) noexcept -> u16 {
    switch (kind) {
    case type_kind::F16:  return 16;
    case type_kind::F32:  return 32;
    case type_kind::F64:  return 64;
    case type_kind::F80:  return 80;
    case type_kind::F128: return 128;
    default:              return 0;
    }
}

[[nodiscard]] constexpr auto is_comptime_int(type_kind kind) noexcept -> bool {
    return kind == type_kind::COMPTIME_INT;
}

[[nodiscard]] constexpr auto is_comptime_float(type_kind kind) noexcept -> bool {
    return kind == type_kind::COMPTIME_FLOAT;
}

// The width a character literal's untyped constant defaults to
constexpr u16 CHAR_CONSTANT_BITS{21};

[[nodiscard]] constexpr auto is_comptime_numeric(type_kind kind) noexcept -> bool {
    return is_comptime_int(kind) || is_comptime_float(kind);
}

// A comptime literal counts as numeric for arithmetic, comparison, and coercion purposes.
[[nodiscard]] constexpr auto is_numeric(type_kind kind) noexcept -> bool {
    return is_integer(kind) || is_float(kind) || is_comptime_numeric(kind);
}

[[nodiscard]] auto is_implicit_widenable(const type& from, const type& to) noexcept -> bool;
// Whether `from` is an enum an `A || B` merge `to` was built from, at any depth
[[nodiscard]] auto is_enum_widenable(const type& from, const type& to) noexcept -> bool;

[[nodiscard]] constexpr auto is_value_type(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::VOID_:
    case type_kind::NORETURN:
    case type_kind::OPAQUE:
    case type_kind::INTERFACE:
    case type_kind::DYN:
    case type_kind::BOUND:
    case type_kind::MODULE:
    case type_kind::LABEL:
    case type_kind::POISON:
    case type_kind::UNDEFINED: return false;
    default:                   return true;
    }
}

// Whether a type can bound another: an interface, or one with associated types pinned
[[nodiscard]] constexpr auto is_bound_kind(type_kind kind) noexcept -> bool {
    return kind == type_kind::INTERFACE || kind == type_kind::BOUND;
}

// Whether a type's `mut` and `volatile` describe what it points at or holds, not itself
[[nodiscard]] constexpr auto qualifies_elements(type_kind kind) noexcept -> bool {
    return kind == type_kind::POINTER || kind == type_kind::REFERENCE || kind == type_kind::SLICE ||
           kind == type_kind::ARRAY;
}

// Excludes implicitly structural types like closures, slices, and arrays
[[nodiscard]] constexpr auto is_aggregate(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::STRUCT:
    case type_kind::UNION:
    case type_kind::ENUM:
    case type_kind::INTERFACE: return true;
    default:                   return false;
    }
}

// Excludes interfaces and integral aliases like enums
[[nodiscard]] constexpr auto is_structural(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::STRUCT:
    case type_kind::UNION:
    case type_kind::SLICE:
    case type_kind::ARRAY:
    case type_kind::CLOSURE: return true;
    default:                 return false;
    }
}

class type;

// Types that are all known, like a function's parameters
using type_span = gsl::span<gsl::not_null<type*>>;

// Declared names of user struct/enum/union types, which a type's `mut` and `volatile` copies share
class type_name_map {
  public:
    type_name_map() noexcept = default;
    // Names `parent` holds are found through it, and it must outlive this map
    explicit type_name_map(const type_name_map& parent) noexcept : parent_{parent} {}

    auto               insert_or_assign(const type& t, std::string_view name) -> void;
    [[nodiscard]] auto find(const type& t) const -> stdx::option<std::string_view>;

  private:
    // What a type and its qualified copies have in common
    struct identity {
        usize table;
        u64   instance;

        [[nodiscard]] auto operator==(const identity&) const noexcept -> bool = default;
    };

    struct identity_hash {
        using is_avalanching = void;
        [[nodiscard]] auto operator()(const identity& id) const noexcept -> u64;
    };

  private:
    [[nodiscard]] static auto identity_of(const type& t) -> stdx::option<identity>;

  private:
    ankerl::unordered_dense::map<identity, std::string_view, identity_hash> by_identity_;
    // A named type with no identity, keyed by itself
    ankerl::unordered_dense::map<gsl::not_null<const type*>, std::string_view> by_type_;
    stdx::option<const type_name_map&>                                         parent_;
};

// What an `impl I` / `impl Fn(...)` parameter's argument must satisfy
struct param_bound {
    u32                                     param_index;
    std::vector<gsl::not_null<const type*>> interfaces;
    // `impl Fn(...)`'s signature, resolved per instantiation since it may name the enclosing
    // constructor's parameters
    stdx::option<ast::explicit_type_id> callable;
};

// Every generic function's parameter bounds for a caller in any module to check
using param_bound_map = ankerl::unordered_dense::map<gsl::not_null<const ast::function_expr*>,
                                                     std::vector<param_bound>>;

// Why an implicit `from` -> `to` conversion is rejected, naming user types through `names`
[[nodiscard]] auto cast_rejection_reason(const type&                        from,
                                         const type&                        to,
                                         u32                                ptr_bits,
                                         stdx::option<const type_name_map&> names = stdx::none)
    -> stdx::option<std::string>;

[[nodiscard]] auto is_same_unqualified(const type& a, const type& b) noexcept -> bool;
[[nodiscard]] auto is_assignable(const type& src, const type& dest) noexcept -> bool;
// Whether `t` mentions `mut?` anywhere in its view or element types
[[nodiscard]] auto contains_poly(const type& t) noexcept -> bool;

// Same params/return/variadic/conv, ignoring whether either side is an erased callable
[[nodiscard]] auto is_same_fn_signature(const type& a, const type& b) noexcept -> bool;

// A thin function flows into an erased `fn(...)` slot, never the reverse
[[nodiscard]] auto is_fn_assignable(const type& src, const type& dest) noexcept -> bool;

// A bare `fn(...)` value: the `{ctx, code}` pair rather than a thin code pointer
[[nodiscard]] auto is_erased_fn(const type& t) noexcept -> bool;

// `fn(...)` or `^fn(...)`: both lower to the same two-word `{ctx, code}` pair
[[nodiscard]] auto is_fat_callable(const type& t) noexcept -> bool;

// True when `t` still contains an unbound generic parameter rather than a fully concrete type.
[[nodiscard]] auto is_generic_type(const type& t, bool unmodified = true) noexcept -> bool;

// A `type`-kinded slot that takes a type argument, as opposed to a still-deferred `[n]T`
[[nodiscard]] auto is_type_parameter_slot(const type& t) noexcept -> bool;

// True when a value of `t` holds a `type`, so it only exists at compile time and has no runtime
// representation
[[nodiscard]] auto holds_type_values(const type& t) noexcept -> bool;

// A value of `t` has no runtime form: it holds a `type`, or is an untyped number
[[nodiscard]] auto only_at_comptime(const type& t) noexcept -> bool;

namespace types {

struct unresolved {};
struct poison {};

using builtin_type = stdx::monostate;

// Which C type an integer is, sized for the target; `NONE` for `iN` / `uN`
enum class c_int_type : u8 {
    NONE,
    CHAR,
    SHORT,
    USHORT,
    INT,
    UINT,
    LONG,
    ULONG,
    LONGLONG,
    ULONGLONG,
};

struct integer {
    u16        bits;
    bool       is_signed;
    c_int_type c_type{c_int_type::NONE};

    [[nodiscard]] constexpr auto operator==(const integer&) const noexcept -> bool = default;
};

struct slice {
    type& underlying;
    bool  null_terminated;
    // `[]align(n) T`'s `n`
    stdx::option<sema::alignment> alignment{};
};

struct array {
    type& underlying;
    usize len;
    bool  null_terminated;
};

// `@Vector(len, T)`: `len` lanes of `T`, operated on together
struct vector {
    type& underlying;
    u32   len;
};

struct pointer {
    type& underlying;
    // `^align(n) T`'s `n`
    stdx::option<sema::alignment> alignment{};
};

struct reference {
    type& underlying;
};

struct enum_t {
    gsl::span<const ast::enum_expr::enumeration> ast_enumerations;
    bool                                         non_exhaustive;
    type&                                        underlying;
    gsl::span<stdx::option<type&>>               members;
    mod::module_t&                               enclosing;
    // The enums an `A || B` merge was built from, empty for any other enum
    gsl::span<const gsl::not_null<type*>> merged_from{};
    // Each variant's declared name, in declaration order
    gsl::span<const std::string_view> variant_names{};
    // The expression in `enclosing` that declares it, none for a type a builtin built
    stdx::option<ast::node_id> node{};
    // The values an exhaustive enum's backing integer may hold, which cover its declared ones
    stdx::option<valid_range> valid{};
    // Each variant's value as 128 two's-complement bits, empty for an enum no declaration made
    gsl::span<const u128> variant_values{};

    [[nodiscard]] auto variant_count() const noexcept -> usize { return variant_names.size(); }

    [[nodiscard]] auto type_at(usize idx, type& object_type) const noexcept -> type& {
        // The index location entirely depends on the number of variants which always come first
        const auto enumeration_count{variant_count()};
        ASSERT(idx < enumeration_count + members.size(), "Index exceeds enum's types");
        if (idx < enumeration_count) { return object_type; }
        return *members[idx - enumeration_count];
    }
    // `none` for a member whose type is still being resolved
    [[nodiscard]] auto type_at_opt(usize idx, type& object_type) const noexcept
        -> stdx::option<type&> {
        if (idx < variant_count()) { return object_type; }
        const auto member{idx - variant_count()};
        if (member >= members.size()) { return stdx::none; }
        return members[member];
    }
};

struct union_t {
    gsl::span<stdx::option<type&>>          fields;
    gsl::span<const ast::union_expr::field> ast_fields;
    gsl::span<stdx::option<type&>>          members;
    mod::module_t&                          enclosing;
    bool                                    is_untagged{false};
    bool                                    is_c_abi{false};
    bool                                    is_packed{false};
    // The enum a `union(MyEnum)` is tagged by, whose variants its fields name
    stdx::option<type&> tag_enum{};
    // Each field's declared name, in declaration order
    gsl::span<const std::string_view> field_names{};
    // Each field's `@[mark(M)]` types
    gsl::span<const gsl::span<const gsl::not_null<type*>>> field_markers{};
    // The integer a `packed T(iN)` declares as its backing, else the unsigned one its fields fill
    stdx::option<type&> backing{};
    // The expression in `enclosing` that declares it, none for a type a builtin built
    stdx::option<ast::node_id> node{};
    // Whether each field is `@[flatten]`, its own fields reachable from this union
    gsl::span<const bool> field_flattened{};

    [[nodiscard]] constexpr auto is_bit_packed() const noexcept -> bool {
        return is_packed && !is_c_abi;
    }

    [[nodiscard]] constexpr auto is_field_flattened(usize idx) const noexcept -> bool {
        return idx < field_flattened.size() && field_flattened[idx];
    }

    // The index location entirely depends on the number of fields which always come first
    [[nodiscard]] auto type_at(usize idx) const noexcept -> type& {
        ASSERT(idx < fields.size() + members.size(), "Index exceeds union's types");
        if (idx < fields.size()) { return *fields[idx]; }
        return *members[idx - fields.size()];
    }

    // Null while the member at `idx` is itself still being resolved (e.g. a recursive method)
    [[nodiscard]] auto type_at_opt(usize idx) const noexcept -> stdx::option<type&> {
        ASSERT(idx < fields.size() + members.size(), "Index exceeds union's types");
        return idx < fields.size() ? fields[idx] : members[idx - fields.size()];
    }
};

struct struct_t {
    gsl::span<stdx::option<type&>>           fields;
    gsl::span<const ast::struct_expr::field> ast_fields;
    gsl::span<stdx::option<type&>>           members;
    mod::module_t&                           enclosing;
    bool                                     is_c_abi{false};
    bool                                     is_packed{false};
    gsl::span<stdx::option<alignment>>       field_alignments;
    // Each field's declared name, in declaration order
    gsl::span<const std::string_view> field_names{};
    // Whether each field is `pub`, for a struct with no declaration in any AST
    gsl::span<const bool> field_public{};
    // Each field's `@[mark(M)]` types
    gsl::span<const gsl::span<const gsl::not_null<type*>>> field_markers{};
    // The integer a `packed T(iN)` declares as its backing, else the unsigned one its fields fill
    stdx::option<type&> backing{};
    // The expression in `enclosing` that declares it, none for a type a builtin built
    stdx::option<ast::node_id> node{};
    // A tuple, `struct { T0, T1 }`: structural, its fields named `0`, `1`, ...
    bool is_tuple{false};
    // Structural, with no declaration: a tuple, or the type of an untyped `.{ .a = x }`
    bool is_anonymous{false};
    // The values each `@[excludes(...)]` field may hold
    gsl::span<const stdx::option<valid_range>> field_valid{};
    // Whether each field is `@[flatten]`, its own fields reachable from this struct
    gsl::span<const bool> field_flattened{};
    // `@[pinned]`: never copied out of a place, as a frame isn't
    bool is_pinned{false};

    [[nodiscard]] constexpr auto is_bit_packed() const noexcept -> bool {
        return is_packed && !is_c_abi;
    }

    [[nodiscard]] constexpr auto is_field_flattened(usize idx) const noexcept -> bool {
        return idx < field_flattened.size() && field_flattened[idx];
    }

    [[nodiscard]] constexpr auto is_field_public(usize idx) const noexcept -> bool {
        if (idx < ast_fields.size()) { return ast_fields[idx].is_public(); }
        return idx < field_public.size() && field_public[idx];
    }

    // The values field `idx` may hold, none for a field with no `@[excludes(...)]`
    [[nodiscard]] constexpr auto valid_of(usize idx) const noexcept -> stdx::option<valid_range> {
        return idx < field_valid.size() ? field_valid[idx] : stdx::none;
    }

    // The `@[align(n)]` requested for field `idx`
    [[nodiscard]] constexpr auto explicit_field_alignment(usize idx) const noexcept
        -> stdx::option<alignment> {
        return idx < field_alignments.size() ? field_alignments[idx] : stdx::none;
    }

    // The index location entirely depends on the number of fields which always come first
    [[nodiscard]] auto type_at(usize idx) const noexcept -> type& {
        ASSERT(idx < fields.size() + members.size(), "Index exceeds struct's types");
        if (idx < fields.size()) { return *fields[idx]; }
        return *members[idx - fields.size()];
    }

    // Null while the member at `idx` is itself still being resolved (e.g. a recursive method)
    [[nodiscard]] auto type_at_opt(usize idx) const noexcept -> stdx::option<type&> {
        ASSERT(idx < fields.size() + members.size(), "Index exceeds struct's types");
        return idx < fields.size() ? fields[idx] : members[idx - fields.size()];
    }
};

struct function {
    type_span               params;
    type&                   return_type;
    bool                    has_self;
    bool                    is_variadic{false};
    ast::calling_convention conv{ast::calling_convention::C};
    bool                    erased{false}; // a `{ctx, code}` callable rather than a thin code ptr
};

// A declared `opaque { ... }`, which has members and no size
struct opaque_t {
    mod::module_t& enclosing;
    // The expression in `enclosing` that declares it
    stdx::option<ast::node_id> node{};
};

// Carries no storage and is never a value type; it only describes a contract
struct interface_t {
    type_span                   method_sigs;        // resolved `types::function` per method
    gsl::span<usize>            method_src_indices; // index into `ast_methods`
    gsl::span<std::string_view> method_names;
    gsl::span<bool>             method_is_pub; // false => sealed to `enclosing`
    usize                       requirement_count{0};

    gsl::span<std::string_view> assoc_type_names;
    gsl::span<std::string_view> assoc_const_names;

    gsl::span<const ast::interface_expr::method>      ast_methods;
    gsl::span<const ast::interface_expr::assoc_type>  ast_assoc_types;
    gsl::span<const ast::interface_expr::assoc_const> ast_assoc_consts;
    mod::module_t&                                    enclosing;
};

struct dyn_t {
    type&     interface;      // the `types::interface_t` this object is erased to
    type_span assoc_bindings; // bound assoc types in interface order
};

struct bound_t {
    type&                             interface;
    gsl::span<const std::string_view> names; // the bound associated types, as written
    type_span                         types; // what each of `names` must be
};

// Where a frame keeps the layout its split body settles on, once
struct frame_storage {
    stdx::option<type&> layout{};
    // Splits the body when its layout is first asked for
    std::function<void()> on_demand{};
};

struct frame_t {
    u32                           id;
    std::string_view              name; // the function it belongs to
    gsl::not_null<frame_storage*> storage;
};

// How a closure stores one of its captured free variables in its environment
enum class capture_mode : u8 {
    VALUE,   // `T`: Copyable  and never mutated by the closure body
    REF,     // `&T`: an aggregate that the closure body only ever reads
    MUT_REF, // `&mut T`: the closure body assigns to it or takes `&mut`/`^mut` of it
    OWNED,   // `T`: a copy of the closure's own, which its body changes across calls
};

struct closure_capture {
    std::string_view     name;
    gsl::not_null<type*> captured_type;
    gsl::not_null<type*> storage_type;
    capture_mode         mode;
    // A copy the body reads through a load, as a capture it would have borrowed
    bool as_place{false};
};

struct closure_t {
    gsl::span<closure_capture> captures;
    type&                      signature;      // the public call shape: params/return as written
    type&                      impl_signature; // `signature` plus a synthetic `&mut self` param
};

struct module_t {
    mod::module_t& imported;
};

constexpr usize MAX_BUILTIN_PARAMS{7}; // `@cmpxchgWeak`/`@cmpxchgStrong` need the most, at 7
using builtin_params = stdx::fixed::vector<gsl::not_null<type*>, MAX_BUILTIN_PARAMS>;

struct builtin_function {
    builtin_params params;
    type&          return_type;
};

struct meta_type {
    type& instance;
};

// What a bounded-body check knows of a stand-in: its parameter's name
struct stand_in {
    std::string_view name;
    u32              id;
};

// `Ctor(auto, ...)`, an `auto` that only takes an instance of one type ctor whose args fit
struct ctor_pattern {
    std::string_view     display; // as written, as in `Option(auto)`
    u32                  owner;   // the ctor's unit and declaration
    u32                  decl;
    gsl::span<ip::index> args;
    // The ctor's `param` instructions, whose defaults stand for the arguments left off
    gsl::span<u32> params;
    // The ctor as a value, which builds the instance an untyped literal like `.empty` takes
    stdx::option<ip::index> ctor;
};

struct deferred_call {
    const ast::call_expr& call;
    mod::module_t&        enclosing; // owns `call`'s nodes
};

struct deferred_array {
    const ast::explicit_array_type& array;
    type&                           underlying;
    mod::module_t&                  enclosing; // owns `array`'s dimension node
};

enum class mutability_modifiers : u8 {
    CONSTANT = 1 << 0,
    VOLATILE = 1 << 1,
    POLY     = 1 << 2, // `mut?`: the enclosing function's mutability, always with `CONSTANT`
};

MAKE_ENUM_OPERATORS(mutability_modifiers)

class key_t {
  public:
    template <typename... Markers>
    constexpr key_t(type_kind kind, mutability_modifiers mut, Markers&&... markers) noexcept
        : kind_{kind}, mut_{mut} {
        (..., markers_.combine(markers));
        // An `INT` key spells its identity as `(bits, is_signed)` markers; mirror them into
        // named fields so width/signedness survive even on an unresolved pooled twin.
        if constexpr (sizeof...(Markers) >= 2 &&
                      (std::integral<std::remove_cvref_t<Markers>> && ...)) {
            if (kind == type_kind::INT || kind == type_kind::COMPTIME_INT) {
                const u64 packed[]{static_cast<u64>(markers)...};
                int_bits_   = static_cast<u16>(packed[0]);
                int_signed_ = packed[1] != 0;
            }
        }
    }

    MAKE_GETTER(kind, type_kind)
    MAKE_GETTER(mut, mutability_modifiers)
    MAKE_GETTER(int_bits, u16)
    MAKE_GETTER(int_signed, bool)

    auto set_mut(mutability_modifiers mut) noexcept -> void { mut_ = mut; }

    // This is a high quality hash for the purposes of `unordered_dense`
    [[nodiscard]] constexpr auto hash() const noexcept -> u64 {
        stdx::hasher h{std::to_underlying(kind_)};
        h.combine(mut_);
        h.combine(markers_);
        return h.finalize();
    }

    // Emplace a hashable marker into the accumulated markers.
    //
    // WARNING: Only imprint onto keys when you are creating a new type. Making a modification to
    // mutability only (before rehashing) should never require a fresh imprint of the previous type!
    // Failing to follow this will completely brick the type checking mechanism.
    template <typename Marker> constexpr auto imprint(const Marker& marker) noexcept -> void {
        markers_.combine(marker);
    }

    [[nodiscard]] constexpr auto operator==(const key_t&) const noexcept -> bool = default;

  private:
    key_t() noexcept = default;

  private:
    type_kind            kind_;
    mutability_modifiers mut_;
    u16                  int_bits_{0};
    bool                 int_signed_{false};
    stdx::hasher         markers_;

    friend class sema::type;
};

namespace mut {

using types::mutability_modifiers;

constexpr auto MUTABLE{static_cast<types::mutability_modifiers>(0)};
constexpr auto CONSTANT{mutability_modifiers::CONSTANT};
constexpr auto VOLATILE{mutability_modifiers::VOLATILE};
constexpr auto CONSTANT_VOLATILE{CONSTANT | VOLATILE};
// `mut?` reads like a constant inside its function, so every write through one is rejected
constexpr auto POLY{CONSTANT | mutability_modifiers::POLY};

[[nodiscard]] constexpr auto from_type_modifier(ast::type_modifier modifier) noexcept
    -> stdx::option<types::mutability_modifiers> {
    using modifier_t = ast::type_modifier::modifier;
    switch (modifier.get_raw()) {
    case modifier_t::VALUE:    return stdx::none;
    case modifier_t::REF:      return types::mut::CONSTANT;
    case modifier_t::MUT_REF:  return types::mut::MUTABLE;
    case modifier_t::PTR:      return types::mut::CONSTANT;
    case modifier_t::MUT_PTR:  return types::mut::MUTABLE;
    case modifier_t::VOLATILE: return types::mut::CONSTANT_VOLATILE;
    case modifier_t::POLY_REF:
    case modifier_t::POLY_PTR: return types::mut::POLY;
    }
}

} // namespace mut

} // namespace types

} // namespace ghoti::sema

template <> struct ankerl::unordered_dense::hash<ghoti::sema::types::key_t> {
    using is_avalanching = void;
    using key_t          = ghoti::sema::types::key_t;
    [[nodiscard]] auto operator()(const key_t& key) const noexcept { return key.hash(); }
};

namespace ghoti::sema {

// A semantic type that is entirely owned by an arena of types
class type {
  public:
    using data_t = stdx::variant<types::unresolved,
                                 types::poison,
                                 types::builtin_type,
                                 types::integer,
                                 types::slice,
                                 types::array,
                                 types::vector,
                                 types::pointer,
                                 types::reference,
                                 types::enum_t,
                                 types::union_t,
                                 types::struct_t,
                                 types::opaque_t,
                                 types::interface_t,
                                 types::dyn_t,
                                 types::bound_t,
                                 types::frame_t,
                                 types::module_t,
                                 types::function,
                                 types::closure_t,
                                 types::builtin_function,
                                 types::meta_type,
                                 types::stand_in,
                                 types::ctor_pattern,
                                 types::deferred_call,
                                 types::deferred_array>;

  public:
    ~type() = default;

    type(const type&)                    = delete;
    auto operator=(const type&) -> type& = delete;
    type(type&&) noexcept                = delete;
    auto operator=(type&&) -> type&      = delete;

    MAKE_GETTER(key, const types::key_t&)
    MAKE_DEDUCING_GETTER(data)

    [[nodiscard]] auto get_kind() const noexcept -> type_kind { return key_.get_kind(); }
    // Where the intern pool that created this type holds it
    [[nodiscard]] auto get_ip_index() const noexcept -> ip::index { return ip_index_; }

    // Renders a human-readable form, e.g. "^i32", "[]u8", "fn(i32, ...) -> bool". User aggregates
    // found in `names`, at any depth, render by their declared name.
    [[nodiscard]] auto to_string(stdx::option<const type_name_map&> names = stdx::none) const
        -> std::string;

    // Set once its intern pool froze, after which nothing about the type may change
    [[nodiscard]] auto is_sealed() const noexcept -> bool { return sealed_; }

    // Intended for use on pass 1 only
    constexpr auto set_symbol_table_idx(usize idx) noexcept -> void {
        ASSERT(!sealed_ || symbol_table_idx_ == stdx::opt_size{idx}, SEALED);
        symbol_table_idx_.emplace(idx);
    }

    [[nodiscard]] auto has_symbol_table_idx() const noexcept -> bool {
        return symbol_table_idx_.has_value();
    }

    [[nodiscard]] auto get_symbol_table_idx() const noexcept { return *symbol_table_idx_; }
    [[nodiscard]] auto get_symbol_table_idx_opt() const noexcept { return symbol_table_idx_; }

    // None for a type that is not a constructor instance (or is the ctor's own template)
    constexpr auto set_instance_id(stdx::option<instance_id> id) noexcept -> void {
        ASSERT(!sealed_ || instance_id_ == id, SEALED);
        instance_id_ = id;
    }
    [[nodiscard]] auto get_instance_id() const noexcept -> stdx::option<instance_id> {
        return instance_id_;
    }

    // A generic function's own type also types it as a value: whatever it captured, or nothing
    constexpr auto mark_generic_value() noexcept -> void {
        ASSERT(!sealed_ || generic_value_, SEALED);
        generic_value_ = true;
    }
    constexpr auto set_generic_env(type& env) noexcept -> void {
        ASSERT(!sealed_ || generic_env_.get() == &env, SEALED);
        generic_env_ = env;
    }
    [[nodiscard]] auto is_generic_value() const noexcept -> bool { return generic_value_; }
    [[nodiscard]] auto get_generic_env() const noexcept -> stdx::option<const type&> {
        return generic_env_;
    }

    // A modifier twin (`const`/`volatile`) denotes the same nominal type as `src`
    constexpr auto copy_identity_from(const type& src) noexcept -> void {
        if (src.symbol_table_idx_) { set_symbol_table_idx(*src.symbol_table_idx_); }
        if (src.instance_id_) { set_instance_id(src.instance_id_); }
    }

    [[nodiscard]] auto is_resolved() const noexcept -> bool {
        return !data_.is<types::unresolved>();
    }

    template <typename Resolvee, typename... Args> auto resolve(Args&&... args) noexcept -> void {
        ASSERT(!sealed_, SEALED);
        data_.emplace<Resolvee>(std::forward<Args>(args)...);
    }

    // Resolves only if not already resolved, returning true if modified
    template <typename Resolvee, typename... Args>
    auto resolve_if(Args&&... args) noexcept -> bool {
        if (is_resolved()) { return false; }
        data_.emplace<Resolvee>(std::forward<Args>(args)...);
        return true;
    }

    // Returns the memory address of the Type for a Key's hash
    [[nodiscard]] constexpr auto hash() const noexcept -> u64 {
        return reinterpret_cast<u64>(this);
    }

    [[nodiscard]] constexpr auto is_poison() const noexcept -> bool {
        return key_.get_kind() == type_kind::POISON;
    }

    [[nodiscard]] constexpr auto is_constant() const noexcept -> bool {
        return static_cast<bool>(key_.get_mut() & types::mut::CONSTANT);
    }

    [[nodiscard]] constexpr auto is_volatile() const noexcept -> bool {
        return static_cast<bool>(key_.get_mut() & types::mut::VOLATILE);
    }

    // A `&mut?` / `^mut?` / `[]mut?` / `[N]mut?` container
    [[nodiscard]] constexpr auto is_poly() const noexcept -> bool {
        return static_cast<bool>(key_.get_mut() & types::mutability_modifiers::POLY);
    }

    [[nodiscard]] constexpr auto operator==(const type& other) const noexcept -> bool {
        return this == &other;
    }

  private:
    // This should only be used when allocating an immediately-to-be-filled span
    type() noexcept = default;
    explicit type(types::key_t key) noexcept : key_{key} {}

  private:
    static constexpr std::string_view SEALED{
        "A type of a frozen intern pool was written, which a layer over the pool must never do"};

  private:
    types::key_t              key_;
    ip::index                 ip_index_{};
    stdx::opt_size            symbol_table_idx_;
    stdx::option<instance_id> instance_id_;
    data_t                    data_;
    stdx::option<type&>       generic_env_;
    bool                      generic_value_{false};
    bool                      sealed_{false};

    // Initialization is restricted to the pool's arena exclusively
    friend ghoti::arena;
    friend ip::pool;
};

static_assert(stdx::TriviallyDestructible<type>);

// `{bits, is_signed}` of a resolved `type_kind::INT`, or none for any other kind.
[[nodiscard]] auto as_integer(const type& t) noexcept -> stdx::option<types::integer>;
// The instance id that tells `c_longdouble` apart from the `f64` / `f80` / `f128` it's sized as
inline constexpr instance_id C_LONGDOUBLE_INSTANCE{~u64{0}};
[[nodiscard]] auto           is_c_longdouble(const type& t) noexcept -> bool;
// `i32`, `u7`, or the C type's own name (`c_int`)
[[nodiscard]] auto int_display_name(const types::integer& info) -> std::string;
// Whether every value of `from` is also a value of `to`
[[nodiscard]] auto int_range_fits(const types::integer& from, const types::integer& to) noexcept
    -> bool;

// Bit width of a resolved `type_kind::INT`; asserts the kind.
[[nodiscard]] auto int_width(const type& t) noexcept -> u16;

// Whether the compile-time integer `value` (two's-complement, up to 128 bits) is representable
// in the concrete integer type `target`
[[nodiscard]] auto comptime_int_fits(i128 value, const type& target, u32 ptr_bits) noexcept -> bool;
[[nodiscard]] auto
comptime_int_fits(const big_int& value, const type& target, u32 ptr_bits) noexcept -> bool;

// The format a compile-time float of type `t` is held in; `comptime_float` keeps full `f128`
[[nodiscard]] auto float_format_of(const type& t) noexcept -> stdx::option<float_format>;

// `value` rounded into `t`'s format, unchanged when `t` is not a float type
[[nodiscard]] auto fit_float(f128 value, const type& t) -> f128;

// Bit width of `t` when used as a field of a bit-packed `packed struct`/`packed union`, or
// none when `t` is not packed-eligible. `ptr_bits` sizes pointer-like fields.
[[nodiscard]] auto packed_field_bits(const type& t, u32 ptr_bits) noexcept -> stdx::option<u32>;

// Total backing width `N` of a bit-packed `packed struct`: the sum of its field widths.
// None if any field is ineligible or the sum exceeds `MAX_INT_BITS`.
[[nodiscard]] auto packed_backing_bits(const types::struct_t& s, u32 ptr_bits) noexcept
    -> stdx::option<u32>;

// LSB-first bit offset of field `idx` in a bit-packed `packed struct`.
[[nodiscard]] auto packed_field_offset(const types::struct_t& s, usize idx, u32 ptr_bits) noexcept
    -> u32;

// Backing width `N` of a bit-packed `packed union`: the width of its widest field.
//  None if any field is ineligible or `N` exceeds `MAX_INT_BITS`.
[[nodiscard]] auto packed_union_backing_bits(const types::union_t& u, u32 ptr_bits) noexcept
    -> stdx::option<u32>;

// A data field found by name on a `struct`/`union`
struct field_lookup_result {
    usize index;
    type& field_type;
};
// Whether field `idx` of a struct or union is `@[flatten]`
[[nodiscard]] auto is_flattened_field(const type& aggregate, usize idx) noexcept -> bool;
[[nodiscard]] auto find_aggregate_field(type& denoted, std::string_view name) noexcept
    -> stdx::option<field_lookup_result>;

// The declared name of each field or variant in `items`
template <typename Item>
[[nodiscard]] auto
declared_names(ghoti::arena& arena, const mod::module_t& owner, gsl::span<const Item> items)
    -> gsl::span<const std::string_view> {
    auto names{arena.make_span<std::string_view>(items.size())};
    for (usize i{0}; i < items.size(); ++i) {
        names[i] = owner.ast.get_as<ast::identifier_expr>(items[i].name).name;
    }
    return names;
}

// All associated type lifetimes are tied to the pool, which interns them as `ip` entries
//
// Can be constructed as a layer over `parent`, whose intern pool must be frozen and outlive it. A
// type the parent holds is found there, and anything new is allocated in `arena`
class type_pool {
  public:
    explicit type_pool(ghoti::arena& arena);
    type_pool(ghoti::arena& arena, const type_pool& parent);
    ~type_pool();

    MAKE_MOVE_CONSTRUCTABLE_ONLY(type_pool)

    [[nodiscard]] auto arena() noexcept -> auto& { return arena_; }
    // The intern pool every type is created in, which also holds the interned values
    [[nodiscard]] auto intern(this auto&& self) noexcept -> auto& { return *self.intern_; }

    // Gets a type by its key or emplace's it into the internal cache
    [[nodiscard]] auto operator[](const types::key_t& key) -> gsl::not_null<type*> {
        return get_or_emplace(key);
    }

    // Allocate a quasi-contiguous span of types with the provided keys
    template <std::same_as<types::key_t>... Keys>
    [[nodiscard]] auto get_many(Keys&&... keys) noexcept -> type_span {
        auto  types{make_uninit_span<gsl::not_null<type*>>(arena_, sizeof...(Keys))};
        usize i{0};
        (..., (types[i++] = get_or_emplace(keys)));
        return types;
    }

    // Allocates the requested number of types but does not initialize any data, so each must be
    // filled before it is read
    [[nodiscard]] auto get_many_unsafe(usize count) noexcept -> type_span;
    // Allocates slots for types that are filled in as they resolve, each empty until then
    [[nodiscard]] auto get_many_pending(usize count) noexcept -> gsl::span<stdx::option<type&>>;
    // The types of slots that have all resolved
    [[nodiscard]] auto settle(gsl::span<const stdx::option<type&>> slots) noexcept -> type_span;

    // Allocate a quasi-contiguous span of types with the same types
    [[nodiscard]] auto get_many(usize count, type& common_type) noexcept -> type_span;

    // Allocate a quasi-contiguous span of types with the same key types
    [[nodiscard]] auto get_many(usize count, types::key_t common_key) noexcept -> type_span {
        return get_many(count, *get_or_emplace(common_key));
    }

    // The type of a value read from a place of type `t`: a value is never `mut` or `volatile`
    template <typename Type> [[nodiscard]] auto value_type(Type& t) -> gsl::not_null<Type*> {
        if (!is_value_type(t.get_kind()) || qualifies_elements(t.get_kind())) { return &t; }
        return with_const(*strip_volatile(t), true);
    }

    template <typename Type> [[nodiscard]] auto strip_const(Type& t) -> gsl::not_null<Type*> {
        if (!t.is_constant()) { return &t; }
        return strip_modifiers(t, types::mut::CONSTANT);
    }

    template <typename Type> [[nodiscard]] auto strip_volatile(Type& t) -> gsl::not_null<Type*> {
        if (!t.is_volatile()) { return &t; }
        return strip_modifiers(t, types::mut::VOLATILE);
    }

    template <typename Type>
    [[nodiscard]] auto with_const(Type& t, bool is_const) -> gsl::not_null<Type*> {
        if (t.is_constant() == is_const) { return &t; }
        if (!is_const) { return strip_modifiers(t, types::mut::CONSTANT); }

        auto key{t.get_key()};
        key.set_mut(key.get_mut() | types::mut::CONSTANT);
        auto new_type{(*this)[key]};
        new_type->template resolve_if<type::data_t>(t.get_data());
        new_type->copy_identity_from(t);
        return new_type;
    }

    template <typename Type>
    [[nodiscard]] auto with_volatile(Type& t, bool is_vol) -> gsl::not_null<Type*> {
        if (t.is_volatile() == is_vol) { return &t; }
        if (!is_vol) { return strip_modifiers(t, types::mut::VOLATILE); }

        auto key{t.get_key()};
        key.set_mut(key.get_mut() | types::mut::VOLATILE);
        auto new_type{(*this)[key]};
        new_type->template resolve_if<type::data_t>(t.get_data());
        new_type->copy_identity_from(t);
        return new_type;
    }

  private:
    [[nodiscard]] auto get_or_emplace(const types::key_t& key) -> gsl::not_null<type*>;
    [[nodiscard]] auto strip_modifiers(const type& old_type, types::mutability_modifiers mut)
        -> gsl::not_null<type*>;

  private:
    ghoti::arena&       arena_;
    stdx::box<ip::pool> intern_;
};

// What `t` points at when it is a pointer or a reference
[[nodiscard]] auto pointee_of(const type& t) noexcept -> stdx::option<type&>;
// The interface a bound names: `I` for `I(Name = T)`, else the type itself
[[nodiscard]] auto bound_interface(type& t) noexcept -> type&;

// Whether `t` is a frame or holds one by value, which may then hold addresses into itself
[[nodiscard]] auto is_pinned(const type& t) noexcept -> bool;

// The types declared `@[move_only]`
using move_only_set = ankerl::unordered_dense::set<const type*>;
// Whether `t` is in `marked` or holds such a value, so a by-value use of one needs `move`
[[nodiscard]] auto is_move_only(const move_only_set& marked, const type& t) noexcept -> bool;
// The way from `t` to the move-only value it holds, like `.conn.fd`: empty when `t` is marked
[[nodiscard]] auto move_only_path(const move_only_set& marked, const type& t) -> std::string;
// The marked type at the end of that path
[[nodiscard]] auto move_only_root(const move_only_set& marked, const type& t) noexcept
    -> stdx::option<const type&>;

// Gives `frame` the layout its split body made, once
auto settle_frame(type& frame, type& layout) -> void;
// What `frame` is laid out as, settling it first when it has a way to
[[nodiscard]] auto frame_layout(const type& frame) -> stdx::option<type&>;

// `t` as a tuple, `struct { T0, T1 }`, when it is one
[[nodiscard]] auto tuple_of(const type& t) noexcept -> stdx::option<const types::struct_t&>;
[[nodiscard]] auto is_tuple(const type& t) noexcept -> bool;
// `t` as a structural struct when it is one: a tuple, or an anonymous struct
[[nodiscard]] auto structural_of(const type& t) noexcept -> stdx::option<const types::struct_t&>;
// `t` as the anonymous struct an untyped `.{ .a = x }` has, when it is one
[[nodiscard]] auto anonymous_struct_of(const type& t) noexcept
    -> stdx::option<const types::struct_t&>;

// The most lanes a `@Vector` may have: past this LLVM's code generation time grows quadratically,
// and at 65536 lanes it fails outright
constexpr u32 MAX_VECTOR_LEN{1U << 12U};

// The widest integer type, `u65535`, which also bounds a packed aggregate's backing integer
constexpr u32 MAX_INT_BITS{65'535};

[[nodiscard]] auto vector_of(const type& t) noexcept -> stdx::option<const types::vector&>;
[[nodiscard]] auto is_vector(const type& t) noexcept -> bool;

// A vector's lane type, else `t` itself
template <typename Type> [[nodiscard]] auto lane_type_of(Type& t) noexcept -> Type& {
    if (const auto v{t.get_data().template as_opt<types::vector>()}) { return v->underlying; }
    return t;
}

// A vector's width with its lanes back to back and no padding, `bool`s as single bits
[[nodiscard]] auto vector_bits(const types::vector& vec, u32 ptr_bits) noexcept -> u64;

// `[N]T` and `@Vector(N, T)` in either order, which convert into each other by value
[[nodiscard]] auto is_array_vector_pair(const type& a, const type& b) noexcept -> bool;

// Why `lane` can't be a `@Vector` lane, or none when it can
[[nodiscard]] auto vector_lane_rejection(const type& lane) -> stdx::option<std::string>;

// Unwraps meta_type to obtain the denoted underlying instance type
// The signature behind a function value typed directly, by reference, or by pointer
[[nodiscard]] auto signature_of(const type& fn_value_type) noexcept
    -> stdx::option<const types::function&>;

template <typename Type> [[nodiscard]] auto denoted_type(Type& t) noexcept -> Type& {
    if (t.get_kind() == type_kind::TYPE) {
        if (const auto meta{t.get_data().template as_opt<types::meta_type>()}) {
            return meta->instance;
        }
    }
    return t;
}

// The erased function behind a `fn(...)` or `^fn(...)`
[[nodiscard]] auto fat_callable_fn(const type& t) noexcept -> stdx::option<const types::function&>;

} // namespace ghoti::sema

template <> struct ankerl::unordered_dense::hash<ghoti::sema::type> {
    using is_avalanching = void;
    using type_t         = ghoti::sema::type;
    [[nodiscard]] static auto operator()(const type_t& type) noexcept { return type.hash(); }
};
