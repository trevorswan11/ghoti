#pragma once

#include <concepts>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <type_traits>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/enum.hh>
#include <stdx/fixed/vector.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/type_traits.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "support/arena.hh"
#include "support/int128.hh"
#include "types/alignment.hh"
#include "types/instance_id.hh"
#include "types/ip/index.hh"
#include "types/valid_range.hh"

namespace ghoti::ast {

class AST;
struct explicit_array_type;

} // namespace ghoti::ast
namespace ghoti::ip { class pool; }       // namespace ghoti::ip
namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::types {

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

class type;

[[nodiscard]] constexpr auto is_integer(type_kind kind) noexcept -> bool {
    switch (kind) {
    case type_kind::INT:
    case type_kind::ISIZE:
    case type_kind::USIZE: return true;
    default:               return false;
    }
}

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

[[nodiscard]] constexpr auto is_comptime_numeric(type_kind kind) noexcept -> bool {
    return is_comptime_int(kind) || is_comptime_float(kind);
}

// A comptime literal counts as numeric for arithmetic, comparison, and coercion purposes.
[[nodiscard]] constexpr auto is_numeric(type_kind kind) noexcept -> bool {
    return is_integer(kind) || is_float(kind) || is_comptime_numeric(kind);
}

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

// Types that are all known, like a function's parameters
using type_span = gsl::span<gsl::not_null<type*>>;

// Names user types by their declarations, in `type/names.hh`
class type_name_map;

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
    stdx::option<types::alignment> alignment{};
};

// An array's or vector's element count, unknown only while a body is checked for every length
class element_count {
  public:
    constexpr element_count(usize count) noexcept : known_{count} {}

    // The value of the parameter `name`, or of a computation when it has no name
    [[nodiscard]] static constexpr auto unknown(std::string_view name, u64 id) noexcept
        -> element_count {
        element_count out{0};
        out.known_.reset();
        out.name_ = name;
        out.id_   = id;
        return out;
    }

    // Any count, as the `auto` in `[auto]u8` takes from an argument
    [[nodiscard]] static constexpr auto any() noexcept -> element_count {
        return unknown("auto", ~u64{0});
    }
    [[nodiscard]] constexpr auto is_any() const noexcept -> bool {
        return !known_ && id_ == ~u64{0};
    }

    [[nodiscard]] constexpr auto known() const noexcept -> stdx::option<usize> { return known_; }
    // The count in a function that is emitted, whose lengths are all known
    [[nodiscard]] auto count() const noexcept -> usize {
        ASSERT(known_, "only a generic body's check leaves a length unknown, and emits nothing");
        return *known_;
    }
    [[nodiscard]] constexpr auto name() const noexcept -> std::string_view { return name_; }
    [[nodiscard]] constexpr auto id() const noexcept -> u64 { return id_; }

    [[nodiscard]] constexpr auto operator==(const element_count& other) const noexcept -> bool {
        return known_ == other.known_ && id_ == other.id_;
    }

    // `4`, the parameter's name, or `_`
    [[nodiscard]] auto to_string() const -> std::string;
    // What a symbol spells it as, apart for every length
    [[nodiscard]] auto symbol() const -> std::string;

  private:
    stdx::option<usize> known_;
    std::string_view    name_;
    u64                 id_{0};
};

struct array {
    type&         underlying;
    element_count len;
    bool          null_terminated;
};

// `@Vector(len, T)`: `len` lanes of `T`, operated on together
struct vector {
    type&         underlying;
    element_count len;
};

struct pointer {
    type& underlying;
    // `^align(n) T`'s `n`
    stdx::option<types::alignment> alignment{};
    // The address of memory holding a `fn(...)`, where a `^fn(...)` is itself the callable
    bool to_fn_slot{false};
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
    // Each variant's value as two's-complement words, as many for each, or none if not declared
    gsl::span<const u64> variant_words{};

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
    // `@[layout(.declared)]`: fields stay in declaration order
    bool is_declared_order{false};
    // Whether each field is `mut`, for a struct with no declaration in any AST
    gsl::span<const bool> field_mutable{};

    [[nodiscard]] constexpr auto is_bit_packed() const noexcept -> bool {
        return is_packed && !is_c_abi;
    }

    [[nodiscard]] constexpr auto is_field_flattened(usize idx) const noexcept -> bool {
        return idx < field_flattened.size() && field_flattened[idx];
    }

    [[nodiscard]] constexpr auto is_field_public(usize idx) const noexcept -> bool {
        return field_access(idx) == ast::access_level::EVERYWHERE;
    }

    // How far field `idx` can be used from
    [[nodiscard]] constexpr auto field_access(usize idx) const noexcept -> ast::access_level {
        if (idx < ast_fields.size()) { return ast_fields[idx].access(); }
        return idx < field_public.size() && field_public[idx] ? ast::access_level::EVERYWHERE
                                                              : ast::access_level::FILE;
    }

    // Whether field `idx` is `mut`, written through a shared reference to the struct
    [[nodiscard]] constexpr auto is_field_mutable(usize idx) const noexcept -> bool {
        if (idx < ast_fields.size()) { return ast_fields[idx].is_mutable; }
        return idx < field_mutable.size() && field_mutable[idx];
    }

    [[nodiscard]] constexpr auto has_mutable_field() const noexcept -> bool {
        for (usize i{0}; i < fields.size(); ++i) {
            if (is_field_mutable(i)) { return true; }
        }
        return false;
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

// `!I` as a bound, met by a type a negative impl says never implements `interface`
struct negated_t {
    type& interface;
};

struct bound_t {
    type&                             interface;
    gsl::span<const std::string_view> names; // the bound associated types, as written
    type_span                         types; // what each of `names` must be
};

// Where a frame keeps the layout its split body settles on, once
struct frame_storage {
    stdx::option<type&> layout{};
    // Each value the frame keeps, as those that share memory show in the layout as one
    std::vector<gsl::not_null<type*>> kept{};
    // Splits the body when its layout is first asked for
    std::function<void()> on_demand{};
    // Whether a `defer` of its body waits, so stopping it may take more polls
    bool stops_late{false};
    // Whether its body is being analyzed, which can't be asked for its own layout
    bool analyzing{false};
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
    mod::module_t&               imported;
    const std::filesystem::path& path; // `imported`'s, so naming it needs no module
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
    const ast::AST&                 ast; // owns `array`'s dimension node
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

    friend class types::type;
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

} // namespace ghoti::types

template <> struct ankerl::unordered_dense::hash<ghoti::types::key_t> {
    using is_avalanching = void;
    using key_t          = ghoti::types::key_t;
    [[nodiscard]] auto operator()(const key_t& key) const noexcept { return key.hash(); }
};

namespace ghoti::types {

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
                                 types::negated_t,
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

} // namespace ghoti::types

template <> struct ankerl::unordered_dense::hash<ghoti::types::type> {
    using is_avalanching = void;
    using type_t         = ghoti::types::type;
    [[nodiscard]] static auto operator()(const type_t& type) noexcept { return type.hash(); }
};
