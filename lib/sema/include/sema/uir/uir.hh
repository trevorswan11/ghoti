#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/enum.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/access_level.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "module/sema/error.hh"

namespace ghoti::sema::uir {

enum class tag : u8 {
#define UIR_TAG(name, payload) name,
#include "sema/uir/tags.def"
#undef UIR_TAG
};

// Whether `t` is an operator a program's own type can define, by an impl of a `std.ops` interface
[[nodiscard]] constexpr auto is_overloadable(tag t) noexcept -> bool {
    switch (t) {
    case tag::add:
    case tag::sub:
    case tag::mul:
    case tag::div:
    case tag::mod:
    case tag::bit_and:
    case tag::bit_or:
    case tag::bit_xor:
    case tag::shl:
    case tag::shr:
    case tag::neg:
    case tag::bit_not: return true;
    default:           return false;
    }
}

enum class payload_kind : u8 {
    NONE,
    UN,
    BIN,
    STR,
    INT,
    PL,
};

[[nodiscard]] auto payload_of(tag t) noexcept -> payload_kind;
[[nodiscard]] auto tag_name(tag t) noexcept -> std::string_view;
// Whether `t` only ends an arm, dropping what it leaves before it yields
[[nodiscard]] constexpr auto ends_arm(tag t) noexcept -> bool {
    return t == tag::yield || t == tag::drops || t == tag::drop_temps || t == tag::drop_subject;
}

// Operands every module shares, so they need no instruction of their own
#define FOREACH_UIR_WELL_KNOWN(X) \
    X(none)                       \
    X(u8_type)                    \
    X(i8_type)                    \
    X(u16_type)                   \
    X(i16_type)                   \
    X(u32_type)                   \
    X(i32_type)                   \
    X(u64_type)                   \
    X(i64_type)                   \
    X(u128_type)                  \
    X(i128_type)                  \
    X(usize_type)                 \
    X(isize_type)                 \
    X(f16_type)                   \
    X(f32_type)                   \
    X(f64_type)                   \
    X(f80_type)                   \
    X(f128_type)                  \
    X(bool_type)                  \
    X(void_type)                  \
    X(type_type)                  \
    X(auto_type)                  \
    X(opaque_type)                \
    X(noreturn_type)              \
    X(comptime_int_type)          \
    X(comptime_float_type)        \
    X(undefined_type)             \
    X(nullptr_type)               \
    X(c_char_type)                \
    X(c_short_type)               \
    X(c_ushort_type)              \
    X(c_int_type)                 \
    X(c_uint_type)                \
    X(c_long_type)                \
    X(c_ulong_type)               \
    X(c_longlong_type)            \
    X(c_ulonglong_type)           \
    X(c_longdouble_type)          \
    X(c_va_list_type)             \
    X(bool_true)                  \
    X(bool_false)                 \
    X(void_value)                 \
    X(undefined)                  \
    X(nullptr_value)              \
    X(zero_usize)                 \
    X(one_usize)                  \
    X(empty_slice)                \
    X(builtin_module)

// clang-format off
enum class well_known : u32 {
#define UIR_WELL_KNOWN_ENUM(name) name,
    FOREACH_UIR_WELL_KNOWN(UIR_WELL_KNOWN_ENUM)
#undef UIR_WELL_KNOWN_ENUM
};
// clang-format on

// NOLINTNEXTLINE(bugprone-macro-parentheses): the expansions chain into one sum
#define UIR_WELL_KNOWN_COUNT_X(name) +1
inline constexpr u32 WELL_KNOWN_COUNT{0 FOREACH_UIR_WELL_KNOWN(UIR_WELL_KNOWN_COUNT_X)};
#undef UIR_WELL_KNOWN_COUNT_X

[[nodiscard]] auto well_known_name(well_known w) noexcept -> std::string_view;

// An instruction's position in its module
enum class inst_id : u32 {};
// A declaration's position in its module
enum class decl_id : u32 {};
// An import's position in its module
enum class import_id : u32 {};
// Where a body starts in `extra`: its length, then its instruction ids
enum class body_ref : u32 {};

// A well-known constant (operand) below `WELL_KNOWN_COUNT`, else an inst id offset by it
enum class ref : u32 {};

} // namespace ghoti::sema::uir

// `extra[0]` is the zero length every module reserves, so it doubles as the absent body
template <> struct stdx::nullable<ghoti::sema::uir::body_ref> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::sema::uir::body_ref {
        return ghoti::sema::uir::body_ref{0};
    }
    [[nodiscard]] static constexpr auto is_valid(ghoti::sema::uir::body_ref at) noexcept -> bool {
        return at != invalid();
    }
};

template <> struct stdx::nullable<ghoti::sema::uir::ref> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::sema::uir::ref {
        return static_cast<ghoti::sema::uir::ref>(ghoti::sema::uir::well_known::none);
    }
    [[nodiscard]] static constexpr auto is_valid(ghoti::sema::uir::ref r) noexcept -> bool {
        return r != invalid();
    }
};

static_assert(sizeof(stdx::option<ghoti::sema::uir::ref>) == sizeof(ghoti::sema::uir::ref));
static_assert(sizeof(stdx::option<ghoti::sema::uir::inst_id>) == sizeof(ghoti::sema::uir::inst_id));
static_assert(sizeof(stdx::option<ghoti::sema::uir::body_ref>) ==
              sizeof(ghoti::sema::uir::body_ref));

namespace ghoti::sema::uir {

[[nodiscard]] constexpr auto to_ref(well_known w) noexcept -> ref {
    return ref{static_cast<u32>(w)};
}
[[nodiscard]] constexpr auto inst_ref(inst_id inst) noexcept -> ref {
    return ref{std::to_underlying(inst) + WELL_KNOWN_COUNT};
}
[[nodiscard]] constexpr auto as_inst(ref r) noexcept -> stdx::option<inst_id> {
    if (static_cast<u32>(r) < WELL_KNOWN_COUNT) { return stdx::none; }
    return inst_id{static_cast<u32>(r) - WELL_KNOWN_COUNT};
}

// An operand slot as stored in `data`, where `well_known::none` marks it empty
[[nodiscard]] constexpr auto filled(ref r) noexcept -> stdx::option<ref> {
    return stdx::option<ref>{r};
}

// The operand slot an option is stored as, the inverse of `filled`
[[nodiscard]] constexpr auto stored(stdx::option<ref> r) noexcept -> ref { return *r.raw(); }
[[nodiscard]] constexpr auto as_well_known(ref r) noexcept -> stdx::option<well_known> {
    if (as_inst(r)) { return stdx::none; }
    return static_cast<well_known>(static_cast<u32>(r));
}

struct string_ref {
    u32 start{0};
    u32 len{0};
};

union data {
    struct {
        ref operand;
        u32 aux;
    } un;
    struct {
        ref lhs;
        ref rhs;
    } bin;
    string_ref str;
    u64        int_value;
    struct {
        u32 extra;
        u32 len;
    } pl;
};
static_assert(sizeof(data) == 8);

// What an instruction was lowered from, built from an id or straight from a handle
struct source : stdx::variant<ast::node_id, ast::explicit_type_id> {
    using variant::variant;

    template <ast::node_kind... Kinds>
    constexpr source(ast::handle<Kinds...> handle) noexcept // NOLINT
        : variant{ast::node_id{handle}} {}
};

// The kinds of field an `extra` record holds, in the order its schema lists them
enum class field_kind : u8 {
    REF,
    U32,
    STR,   // two words: start and length in the string table
    BODY,  // a length, then that many instruction indices
    REFS,  // a length, then that many refs
    WORDS, // a length, then that many raw words
    DECL,  // a declaration index
    INDEX, // an optional number, such as a match's catch-all arm or a literal's suffix
    INST,  // an optional instruction, such as the first an operand lowers to
    LIST,  // a length, then that many records of `items`
};

struct field {
    field_kind                        kind;
    std::string_view                  name;
    gsl::span<const field>            items{};      // LIST only
    gsl::span<const std::string_view> flag_names{}; // a U32 printed as a set of named bits
    std::string_view (*describe)(u32){nullptr};     // a U32 printed as an enumerator
};

// The layout of a `PL` tag's record. Empty for every other tag
[[nodiscard]] auto schema_of(tag t) noexcept -> gsl::span<const field>;

namespace flags {

enum : u32 {
    // int_lit
    INT_SIGNED = 1U << 0,
    INT_SIZE   = 1U << 1,
    INT_CHAR   = 1U << 2,
    INT_BIG    = 1U << 3,

    // ptr_type, ref_type, slice_type, array_type, ref_of, address_of
    MUT           = 1U << 0,
    VOLATILE      = 1U << 1,
    POLY          = 1U << 2,
    SENTINEL      = 1U << 3,
    PLACE         = 1U << 4, // the operand is a place, not a value
    AWAIT_CLEANUP = 1U << 5, // await_future: inside a `defer`, which cancelling doesn't stop
    LEN_ABSENT    = 1U << 5, // `[]T{...}` sized by its items
    ASSIGNED      = 1U << 6, // field_ptr: the place an assignment writes, which may switch a union
    MUTATED       = 1U << 7, // field_ptr, elem_ptr: a place that may be written through
    PROVEN  = 1U << 8, // field_val, field_ptr: a variant a destructuring's match proved active
    PRELUDE = 1U
        << 11, // field_val: a lowering's reach into `builtin`, which sees its private helpers
    REBORROW = 1U << 9,  // ref_of: a reference already held is passed on as it is
    LENIENT  = 1U << 10, // ref_of: `&mut` where the place may be written, `&` where it may not
    FROM_PTR = 1U << 12, // ref_of: `@refFromPtr`, whose operand is a raw pointer dereferenced

    // fn_type, func
    VARIADIC      = 1U << 0,
    EXTERN_FN     = 1U << 1,
    DYN_FN        = 1U << 2,
    IMPL_FN       = 1U << 3,
    EXPLICIT_CONV = 1U << 4,
    TYPE_EXPR     = 1U << 5,  // a bodyless signature used as a type
    TESTING       = 1U << 6,  // `@[testing]`
    BODYLESS      = 1U << 7,  // a signature with no body, unlike an empty `{}`
    HAS_ERRDEFER  = 1U << 8,  // a body holding an `errdefer`, which needs a fallible result
    GENERATOR     = 1U << 9,  // `gen fn`, whose call makes a `builtin.Generator`
    ASYNC         = 1U << 10, // `async fn`, whose call makes a `builtin.AsyncFrame`

    // struct_decl, union_decl
    AGG_EXTERN = 1U << 0,
    AGG_PACKED = 1U << 1,
    AGG_OPAQUE = 1U << 2, // struct_decl only: an `opaque { ... }`, which has members and no fields
    AGG_PINNED = 1U << 3, // struct_decl only: `@[pinned]`, never copied out of a place
    AGG_MOVE_ONLY = 1U << 4, // `@[move_only]`, never copied implicitly
    AGG_DECLARED  = 1U << 5, // struct_decl only: `@[layout(.declared)]`, fields in declared order
    AGG_MUST_RELEASE = 1U << 6, // `@[must_release]`, an error to let go of
    AGG_ALLOCATOR    = 1U << 7, // struct_decl only: `@[allocator]`, what memory is taken from

    // tuple_type, beside `AGG_EXTERN`: its last element spreads a pack, `struct { Ts... }`
    TUPLE_SPREAD = 1U << 1,

    // enum_decl
    NON_EXHAUSTIVE    = 1U << 0,
    ENUM_MOVE_ONLY    = 1U << 1, // `@[move_only]`
    ENUM_MUST_RELEASE = 1U << 2, // `@[must_release]`

    // param
    PARAM_COMPTIME         = 1U << 0,
    PARAM_COMPTIME_WRITTEN = 1U << 1,
    PARAM_PACK             = 1U << 2,
    PARAM_SELF             = 1U << 3,
    PARAM_DISCARDED        = 1U << 4,
    PARAM_WRITTEN          = 1U << 5,
    PARAM_RELEASES         = 1U << 6,
    PARAM_INVALIDATES      = 1U << 7,
    PARAM_ENDS_CONTENTS    = 1U << 8, // releases or invalidates, `self` included
    PARAM_ON_SUCCESS       = 1U << 9, // with it: only where the call succeeds

    // slice, range
    INCLUSIVE = 1U << 0,
    FOR_RANGE = 1U << 1, // a range a `for` iterates

    // loop, for_iter
    UNROLL   = 1U << 0,
    DO_WHILE = 1U << 1,
    UNWRAPS  = 1U << 2, // `while (x) |v|`
    HAS_COND = 1U << 3,

    // drop_temps
    TEMPS_END  = 1U << 0, // the statement or condition ends here, rather than being left early
    TEMPS_KEPT = 1U << 1, // what is carried on is a temporary of whatever is around it

    // match
    MATCH_COMPTIME = 1U << 0,
    MATCH_BINDING  = 1U << 1, // a destructuring's pattern
    MATCH_SUBJECTS = 1U << 2, // `match (.{ a, b })` matches each value listed in `subjects`
    MATCH_CAPTURE  = 1U << 3, // with `MATCH_BINDING`: a capture's pattern, not a declaration's
    MATCH_UNROLL   = 1U << 4, // the catch-all arm is `unroll |x|`, one arm per value

    // field public, struct field
    PUBLIC = 1U << 0,
    // a struct field declared `mut`
    FIELD_MUT = 1U << 1,
    // `pub(mod)` and `pub(package)`, each in place of `PUBLIC`
    PUBLIC_MODULE  = 1U << 2,
    PUBLIC_PACKAGE = 1U << 3,

    // deref's aux: the pointee as a place to store through, not a value read from it
    DEREF_PLACE = 1U << 0,

    // pat_deref's aux, beside `MUT` and `POLY`: a `^pat` through a pointer, not a `&pat`
    PAT_THROUGH_POINTER = 1U << 3,

    // a capture's `by_ref` word
    CAPTURE_BY_REF   = 1U << 0,
    CAPTURE_UNREAD   = 1U << 1, // only its type or `.len` is read, never its value
    CAPTURE_SHARED   = 1U << 2, // `&x`: the original, read-only
    CAPTURE_OWNED    = 1U << 3, // `mut x`: a copy the body changes across calls
    CAPTURE_EXPLICIT = 1U << 4, // listed in the capture clause, as `x` when no other bit is set
    // `CAPTURE_BY_REF` only for method calls, borrowed when one of them takes `&mut self`
    CAPTURE_RECEIVER = 1U << 5,

    // attribute
    ATTR_READS_PARAMS = 1U << 0, // its arguments read the function's parameters

    // impl_decl
    IMPL_DERIVED = 1U
        << 0, // written by `@[derive(...)]`, so its interface's defaults are all of it
    IMPL_NEGATIVE = 1U << 1, // `impl !I for T {}`, so its target never implements the interface
};

} // namespace flags

// What a `mem_view`'s `aux` says its buffer is for. A memory builtin's destination adds the builtin
inline constexpr u32 MEM_VIEW_SOURCE{0};
inline constexpr u32 MEM_VIEW_RANGE{1};
inline constexpr u32 MEM_VIEW_BUILTIN{2};

enum class unwrap_kind : u32 {
    PROPAGATE,
    ASSERT,
};
enum class union_tag : u32 {
    NONE,
    INFERRED,
    EXPLICIT,
};

enum class decl_kind : u8 {
    VALUE,
    IMPORT,
    TEST,
    IMPL,
    COMPTIME,
};

enum class decl_flags : u32 {
    NONE        = 0,
    PUBLIC      = 1U << 0,
    EXTERN      = 1U << 1,
    EXPORT      = 1U << 2,
    THREADLOCAL = 1U << 3,
    WEAK        = 1U << 4,
    CONSTANT    = 1U << 5,
    LET         = 1U << 6,
    MUT         = 1U << 7,
    COMPTIME    = 1U << 8,
    SYNTHESIZED = 1U << 9,
    // The declaration or one enclosing it is `@[deprecated]`
    QUIET_DEPRECATION = 1U << 10,
    // `pub(mod)` and `pub(package)`, each in place of `PUBLIC`
    PUBLIC_MODULE  = 1U << 11,
    PUBLIC_PACKAGE = 1U << 12,
};
MAKE_ENUM_OPERATORS(decl_flags)

[[nodiscard]] constexpr auto access_flag(ast::access_level level) noexcept -> decl_flags {
    switch (level) {
    case ast::access_level::MODULE:     return decl_flags::PUBLIC_MODULE;
    case ast::access_level::PACKAGE:    return decl_flags::PUBLIC_PACKAGE;
    case ast::access_level::EVERYWHERE: return decl_flags::PUBLIC;
    case ast::access_level::FILE:       break;
    }
    return decl_flags::NONE;
}

// The level of a field's or an interface method's `bits`, and the bits of a level
[[nodiscard]] constexpr auto access_bits(ast::access_level level) noexcept -> u32 {
    switch (level) {
    case ast::access_level::MODULE:     return flags::PUBLIC_MODULE;
    case ast::access_level::PACKAGE:    return flags::PUBLIC_PACKAGE;
    case ast::access_level::EVERYWHERE: return flags::PUBLIC;
    case ast::access_level::FILE:       break;
    }
    return 0;
}
[[nodiscard]] constexpr auto access_in(u32 bits) noexcept -> ast::access_level {
    if ((bits & flags::PUBLIC) != 0) { return ast::access_level::EVERYWHERE; }
    if ((bits & flags::PUBLIC_PACKAGE) != 0) { return ast::access_level::PACKAGE; }
    if ((bits & flags::PUBLIC_MODULE) != 0) { return ast::access_level::MODULE; }
    return ast::access_level::FILE;
}

struct decl {
    decl_kind                  kind{decl_kind::VALUE};
    string_ref                 name{};
    stdx::option<ast::node_id> node{};
    decl_flags                 flags{decl_flags::NONE};
    stdx::option<body_ref>     type_body{};
    stdx::option<body_ref>     value_body{};
    stdx::option<body_ref>     attrs_body{};
    string_ref                 extern_target{};
    string_ref                 link_name{};
    stdx::option<import_id>    import{};
    stdx::option<inst_id>      owner{}; // the namespace's instruction, none for the module

    [[nodiscard]] constexpr auto access() const noexcept -> ast::access_level {
        if (has(decl_flags::PUBLIC)) { return ast::access_level::EVERYWHERE; }
        if (has(decl_flags::PUBLIC_PACKAGE)) { return ast::access_level::PACKAGE; }
        if (has(decl_flags::PUBLIC_MODULE)) { return ast::access_level::MODULE; }
        return ast::access_level::FILE;
    }
    [[nodiscard]] auto has(decl_flags flag) const noexcept -> bool {
        return static_cast<bool>(flags & flag);
    }
};

// An aggregate's, impl's, or the module's own declarations, in source order
struct namespace_info {
    stdx::option<inst_id> owner{}; // none for the module
    std::vector<decl_id>  decls;
};

struct import_info {
    std::string                         spec{}; // a file path, or a library module's name
    bool                                is_library{false};
    ast::node_id                        node;
    stdx::option<std::filesystem::path> path{};
};

// The instructions one exit's copy of a `defer` lowered to: `[first, end)`
struct defer_copy {
    inst_id      first;
    inst_id      end;
    ast::node_id stmt;
};

enum class region_kind : u8 {
    STATIC,   // `'static`, where globals and literals live
    SELF,     // `'self`, what a value's own memory came from
    DECLARED, // one of an enclosing list's
};

enum class region_scope_id : u32 {};

// A region as a type or a bound names it
struct region_ref {
    region_kind     kind{region_kind::STATIC};
    region_scope_id scope{}; // whose list a declared one is in, and where
    u32             index{0};
    source_span     at{};

    [[nodiscard]] auto same_region(const region_ref& other) const noexcept -> bool {
        return kind == other.kind &&
               (kind != region_kind::DECLARED || (scope == other.scope && index == other.index));
    }
};

struct region_decl {
    std::string             name; // without its `'`
    source_span             at{};
    std::vector<region_ref> bounds{}; // what it outlives
    bool                    used{false};
};

// `where 'f: 'ev`, on a region a scope further out declares
struct region_bound {
    region_ref subject;
    region_ref outlives;
};

// `where T: 'a` or `g: impl (I + 'a)`, on all that a value or a type borrows
struct type_bound {
    stdx::option<body_ref> subject{}; // the type's body, none for a parameter's own bound
    u32                    param{0};  // which one that is, leaving `self` out
    region_ref             outlives;
};

// What a function or an impl asks of regions beside its own list
struct region_requirements {
    std::vector<region_bound> regions{};
    std::vector<type_bound>   types{};
    std::vector<region_ref>   result{}; // what a `: impl (I + 'a)` result borrows

    [[nodiscard]] auto empty() const noexcept -> bool {
        return regions.empty() && types.empty() && result.empty();
    }
};

// The regions a function, an aggregate or an impl declares
struct region_scope {
    std::vector<region_decl> declared{};
};

class module_t {
  public:
    module_t();
    ~module_t() = default;
    MAKE_MOVE_ONLY(module_t)

    [[nodiscard]] auto instruction_count() const noexcept -> u32 {
        return static_cast<u32>(tags_.size());
    }
    [[nodiscard]] auto tag_of(inst_id inst) const noexcept -> tag {
        return tags_[std::to_underlying(inst)];
    }
    [[nodiscard]] auto data_of(inst_id inst) const noexcept -> const data& {
        return datas_[std::to_underlying(inst)];
    }
    [[nodiscard]] auto src_of(inst_id inst) const noexcept -> const source& {
        return srcs_[std::to_underlying(inst)];
    }
    [[nodiscard]] auto string(string_ref s) const noexcept -> std::string_view {
        return stdx::string::substr(strings_, s.start, s.len);
    }
    [[nodiscard]] auto extra() const noexcept -> gsl::span<const u32> { return extra_; }
    // An absent body reads as empty
    [[nodiscard]] auto body(stdx::option<body_ref> at) const noexcept -> gsl::span<const inst_id>;

    [[nodiscard]] auto decls() const noexcept -> gsl::span<const decl> { return decls_; }
    [[nodiscard]] auto decl_at(decl_id id) const noexcept -> const decl& {
        return decls_[std::to_underlying(id)];
    }
    [[nodiscard]] auto imports() const noexcept -> gsl::span<const import_info> { return imports_; }
    [[nodiscard]] auto import_at(import_id id) const noexcept -> const import_info& {
        return imports_[std::to_underlying(id)];
    }
    [[nodiscard]] auto root_namespace() const noexcept -> const namespace_info& { return root_; }
    // The module's own namespace when `owner` is none
    [[nodiscard]] auto namespace_of(stdx::option<inst_id> owner) const
        -> stdx::option<const namespace_info&>;
    // The declaration whose value is the aggregate `aggregate`, as `const S = struct { ... }`
    [[nodiscard]] auto declaring_decl(inst_id aggregate) const -> stdx::option<decl_id>;

    auto add(tag t, data d, source src) -> inst_id;
    // Appends a placeholder to fill with `set` once its payload is known, so bodies can refer to it
    auto reserve(source src) -> inst_id;
    auto set(inst_id inst, tag t, data d) noexcept -> void;
    auto intern(std::string_view text) -> string_ref;
    // Appends `words` to `extra` and returns where they start
    auto append_extra(gsl::span<const u32> words) -> u32;
    // An empty body is stored as none
    auto add_body(gsl::span<const inst_id> instructions) -> stdx::option<body_ref>;

    auto               add_decl(decl d) -> decl_id;
    [[nodiscard]] auto decl_at_mut(decl_id id) noexcept -> decl& {
        return decls_[std::to_underlying(id)];
    }
    auto add_import(import_info info) -> import_id;
    auto add_namespace(namespace_info info) -> void;
    auto root_namespace_mut() noexcept -> namespace_info& { return root_; }

    // The arm each `@cfg` group of an aggregate's fields selected, none where none was
    [[nodiscard]] auto field_arms_of(inst_id owner) const -> gsl::span<const stdx::option<u32>>;
    auto               set_field_arms(inst_id owner, std::vector<stdx::option<u32>> arms) -> void;

    // The `defer` or `errdefer` statement whose copy at an exit holds `inst`, innermost first
    [[nodiscard]] auto defer_holding(inst_id inst) const -> stdx::option<ast::node_id>;
    // Records that the instructions from `first` up to the next one added are a copy of `stmt`
    auto add_defer_copy(inst_id first, ast::node_id stmt) -> void;

    // Diagnostic for a mutable-`self` call writing a variable copied earlier by a closure
    [[nodiscard]] auto receiver_writes_of(inst_id call) const -> gsl::span<const sema::diagnostic>;
    auto               add_receiver_write(inst_id call, sema::diagnostic d) -> void;

    auto               add_region_scope(region_scope scope) -> region_scope_id;
    [[nodiscard]] auto region_scope_at(region_scope_id id) const noexcept -> const region_scope& {
        return region_scopes_[std::to_underlying(id)];
    }
    [[nodiscard]] auto region_scope_at_mut(region_scope_id id) noexcept -> region_scope& {
        return region_scopes_[std::to_underlying(id)];
    }
    // The list `inst`, a function, function type, aggregate or impl, declares
    [[nodiscard]] auto regions_declared_by(inst_id inst) const -> stdx::option<region_scope_id>;
    auto               set_declared_regions(inst_id inst, region_scope_id scope) -> void;
    // Every instruction that declares regions, and its list
    [[nodiscard]] auto declared_regions() const noexcept
        -> const ankerl::unordered_dense::map<inst_id, region_scope_id>& {
        return declared_regions_;
    }
    // What the function or impl `inst` asks of regions beside its own list
    [[nodiscard]] auto region_requirements_of(inst_id inst) const
        -> stdx::option<const region_requirements&>;
    auto set_region_requirements(inst_id inst, region_requirements needs) -> void;
    // What a reference, a slice or a `self` borrows from, or a type's name is given
    [[nodiscard]] auto regions_named_by(inst_id inst) const -> gsl::span<const region_ref>;
    auto               set_named_regions(inst_id inst, std::vector<region_ref> regions) -> void;
    [[nodiscard]] auto names_regions() const noexcept -> bool { return !named_regions_.empty(); }
    // `'r` as the source spells it
    [[nodiscard]] auto region_name(const region_ref& region) const -> std::string;

  private:
    std::vector<tag>    tags_;
    std::vector<data>   datas_;
    std::vector<source> srcs_;
    std::vector<u32>    extra_;
    std::string         strings_;
    ankerl::unordered_dense::
        map<std::string, string_ref, stdx::string_transparent_hash, stdx::string_transparent_eq>
                                                                          string_lut_;
    std::vector<decl>                                                     decls_;
    std::vector<import_info>                                              imports_;
    namespace_info                                                        root_;
    ankerl::unordered_dense::map<inst_id, namespace_info>                 namespaces_;
    ankerl::unordered_dense::map<inst_id, std::vector<stdx::option<u32>>> field_arms_;
    ankerl::unordered_dense::map<inst_id, std::vector<sema::diagnostic>>  receiver_writes_;
    std::vector<defer_copy>                                               defer_copies_;
    std::vector<region_scope>                                             region_scopes_;
    ankerl::unordered_dense::map<inst_id, region_scope_id>                declared_regions_;
    ankerl::unordered_dense::map<inst_id, std::vector<region_ref>>        named_regions_;
    ankerl::unordered_dense::map<inst_id, region_requirements>            region_requirements_;
};

// Reads an `extra` record field by field, in schema order
class record_reader {
  public:
    record_reader(const module_t& mod, u32 at) noexcept : mod_{mod}, at_{at} {}

    // A REF field written from a none option reads back as none
    [[nodiscard]] auto ref_field() noexcept -> stdx::option<ref> {
        return stdx::option<ref>{static_cast<ref>(word())};
    }
    [[nodiscard]] auto u32_field() noexcept -> u32 { return word(); }
    [[nodiscard]] auto decl_field() noexcept -> decl_id { return decl_id{word()}; }
    [[nodiscard]] auto index_field() noexcept -> stdx::option<u32>;
    [[nodiscard]] auto inst_field() noexcept -> stdx::option<inst_id> {
        return stdx::option<inst_id>{inst_id{word()}};
    }
    [[nodiscard]] auto str_field() noexcept -> std::string_view;
    [[nodiscard]] auto body_field() noexcept -> gsl::span<const inst_id>;
    [[nodiscard]] auto refs_field() noexcept -> gsl::span<const ref>;
    [[nodiscard]] auto words_field() noexcept -> gsl::span<const u32>;
    [[nodiscard]] auto count() noexcept -> u32 { return word(); }
    [[nodiscard]] auto position() const noexcept -> u32 { return at_; }

    // Reads past a field the caller doesn't need, since fields are only reachable in order
    auto skip_ref() noexcept -> record_reader& { return skip(1); }
    auto skip_u32() noexcept -> record_reader& { return skip(1); }
    auto skip_index() noexcept -> record_reader& { return skip(1); }
    // Where its text starts, and its length
    auto skip_str() noexcept -> record_reader& { return skip(2); }
    auto skip_body() noexcept -> record_reader& { return skip(word()); }
    auto skip_refs() noexcept -> record_reader& { return skip(word()); }

  private:
    auto skip(u32 words) noexcept -> record_reader& {
        at_ += words;
        return *this;
    }
    [[nodiscard]] auto word() noexcept -> u32 { return mod_.extra()[at_++]; }

  private:
    const module_t& mod_;
    u32             at_;
};

inline auto record_reader::words_field() noexcept -> gsl::span<const u32> {
    const auto len{word()};
    const auto out{mod_.extra().subspan(at_, len)};
    at_ += len;
    return out;
}

inline auto record_reader::body_field() noexcept -> gsl::span<const inst_id> {
    const auto words{words_field()};
    return {reinterpret_cast<const inst_id*>(words.data()), words.size()};
}

inline auto record_reader::refs_field() noexcept -> gsl::span<const ref> {
    const auto words{words_field()};
    return {reinterpret_cast<const ref*>(words.data()), words.size()};
}

// Builds an `extra` record field by field, in schema order, then appends it
class record_writer {
  public:
    explicit record_writer(module_t& mod) noexcept : mod_{mod} {}

    auto ref_field(stdx::option<ref> r) -> record_writer& {
        return word(static_cast<u32>(stored(r)));
    }
    auto u32_field(u32 value) -> record_writer& { return word(value); }
    auto decl_field(decl_id id) -> record_writer& { return word(std::to_underlying(id)); }
    auto index_field(stdx::option<u32> index) -> record_writer&;
    // Stores none as the id `stdx::option` keeps for it
    auto inst_field(stdx::option<inst_id> inst) -> record_writer& {
        return word(std::to_underlying(*inst.raw()));
    }
    auto str_field(std::string_view text) -> record_writer&;
    auto body_field(gsl::span<const inst_id> instructions) -> record_writer&;
    auto refs_field(gsl::span<const ref> refs) -> record_writer&;
    auto words_field(gsl::span<const u32> words) -> record_writer&;
    auto count(usize n) -> record_writer& { return word(static_cast<u32>(n)); }

    // Appends the record to `extra` and returns where it starts
    [[nodiscard]] auto finish() -> u32;

  private:
    auto word(u32 value) -> record_writer& {
        words_.emplace_back(value);
        return *this;
    }

  private:
    module_t&        mod_;
    std::vector<u32> words_;
};

// Walks a record by its schema, returning where it ends; used to check what a writer produced
[[nodiscard]] auto record_end(const module_t& mod, tag t, u32 at) -> u32;

// Calls `on_ref` with each operand a record holds and `on_body` with each body, in schema order
template <typename OnRef, typename OnBody>
auto each_field(gsl::span<const field> schema,
                record_reader&         rec,
                const OnRef&           on_ref,
                const OnBody&          on_body) -> void {
    for (const auto& f : schema) {
        switch (f.kind) {
        case field_kind::REF:
            if (const auto r{rec.ref_field()}) { on_ref(*r); }
            break;
        case field_kind::U32:   rec.skip_u32(); break;
        case field_kind::DECL:  DISCARD(rec.decl_field()); break;
        case field_kind::INDEX: rec.skip_index(); break;
        case field_kind::INST:  DISCARD(rec.inst_field()); break;
        case field_kind::STR:   rec.skip_str(); break;
        case field_kind::BODY:  on_body(rec.body_field()); break;
        case field_kind::REFS:
            for (const auto r : rec.refs_field()) { on_ref(r); }
            break;
        case field_kind::WORDS: DISCARD(rec.words_field()); break;
        case field_kind::LIST:
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                each_field(f.items, rec, on_ref, on_body);
            }
            break;
        }
    }
}

// The same for any instruction, whatever its payload
template <typename OnRef, typename OnBody>
auto each_operand(const module_t& mod, inst_id inst, const OnRef& on_ref, const OnBody& on_body)
    -> void {
    const auto  t{mod.tag_of(inst)};
    const auto& d{mod.data_of(inst)};
    switch (payload_of(t)) {
    case payload_kind::NONE:
    case payload_kind::INT:
    case payload_kind::STR:  return;
    case payload_kind::UN:   on_ref(d.un.operand); return;
    case payload_kind::BIN:
        on_ref(d.bin.lhs);
        on_ref(d.bin.rhs);
        return;
    case payload_kind::PL: {
        record_reader rec{mod, d.pl.extra};
        each_field(schema_of(t), rec, on_ref, on_body);
        return;
    }
    }
}

} // namespace ghoti::sema::uir
