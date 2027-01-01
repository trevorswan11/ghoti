#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/access_level.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::sema::analysis {

enum class nominal_state : u8 {
    DECLARED, // Identity and name, enough for a pointer or slice to it
    FIELDS_RESOLVING,
    RESOLVED,
    LAYOUT_RESOLVING, // Inside an `@sizeOf` or `@alignOf` of itself
    FAILED,
};

struct impl_instance;

// A struct, union or enum type a `*_decl` instruction created
struct nominal {
    // Whether the condition of its `@[must_release(...)]` still has to be evaluated
    enum class release_state : u8 {
        SETTLED,
        UNKNOWN,
        ASKING,
    };
    gsl::not_null<const unit*>  owner;
    inst_id                     inst;
    gsl::not_null<types::type*> type;
    std::string                 name;
    nominal_state               state{nominal_state::DECLARED};
    // Created inside a comptime call, whose instance its members would need
    bool in_call{false};
    // How many instances made one another on the way to the body it's declared in
    usize made_depth{0};
    // An enum's value for each variant, in declaration order
    std::vector<big_int> enum_values{};
    // The comptime values its `capture`s read
    std::vector<ip::index> captures{};
    // The captures that hold a pack, as an array of its values, which a member reads as a pack
    std::vector<u32> pack_captures{};
    // The call instance's symbol, which its members are named under
    std::string symbol_prefix{};
    // A ctor instance's member declarations, each analyzed for this instance alone
    ankerl::unordered_dense::map<decl_id, decl_state> members{};
    // The ctor instance whose call created it
    stdx::option<const instance&> creator{};
    // The instance type whose member declares it, whose members it reads by bare name
    stdx::option<nominal&> enclosing{};
    // The parameterized impl instance whose member declares it, read the same way
    stdx::option<impl_instance&> enclosing_impl{};
    // The bounds in force where it's declared, which its members count on
    stdx::option<const bound_scope&> bounds{};
    // The declaration whose value it is, which an interface's default methods are declared under
    stdx::option<decl_id> declaring_decl{};
    // Built by `@Struct`, `@Union`, `@Enum` or `||`, so `inst` is no aggregate declaration
    bool synthesized{false};
    // A built struct's field defaults, by field
    std::vector<stdx::option<ip::index>> synthetic_defaults{};
    release_state                        release{release_state::SETTLED};
    // Which arm each `if` in its field types took
    ankerl::unordered_dense::map<inst_id, bool> picked_arms{};
    // A frozen analysis made it, so an analysis layered over that one must not write it
    bool sealed{false};
};

// One field of a struct or union a builtin builds
struct synthetic_field {
    std::string                    name;
    gsl::not_null<types::type*>    type;
    stdx::option<types::alignment> alignment{};
    bool                           is_public{true};
    // A `@Struct` descriptor's `is_mut`
    bool is_mutable{false};
    // The value a `@Struct` descriptor's `default_value` points at
    stdx::option<ip::index>                  default_value{};
    std::vector<gsl::not_null<types::type*>> markers{};
    // What a `@Struct` descriptor's `excludes` leaves the field to hold
    stdx::option<types::valid_range> valid{};
};

// How a `@Union` descriptor lays its union out
struct synthetic_union {
    bool tagged;
    bool is_extern;
    bool is_packed;
    // The enum a union tagged by its own enum takes its tag from
    stdx::option<types::type&> tag_enum;
};

// Where a struct field's default comes from: a body its declaration gives, or a known value
struct default_source {
    gsl::span<const inst_id> body{};
    stdx::option<ip::index>  known{};
    [[nodiscard]] auto       present() const noexcept -> bool { return !body.empty() || known; }
};

// An `impl` block, registered before any analysis so member lookups can find it
struct impl_entry {
    gsl::not_null<const unit*> owner;
    decl_id                    decl;
    inst_id                    inst;
    // An interface a derived impl's interface requires, which the derive implements beside it
    stdx::option<types::type&> derived_as{};
    // The nested or local type that derives it, where a module-level derive names its target
    stdx::option<types::type&> derived_for{};
    // Whether it is one of the language's own operators, which only numbers and vectors have
    bool of_numbers{false};
    // `impl !I for T {}`, by which the types it covers never implement its interface
    bool negative{false};
    // Stands for a blanket impl on a type whose own methods meet the interface, and writes nothing
    bool met_by_type{false};
};

// An impl applied to one target type, with its parameters bound for that target
struct impl_instance {
    gsl::not_null<const impl_entry*> entry;
    gsl::not_null<types::type*>      target;
    // One per impl parameter
    std::vector<ip::index>     params;
    stdx::option<types::type&> interface;
    // The prefix a parameterized impl's methods are named under
    std::string prefix;
    // Each member declaration's analysis for this target
    ankerl::unordered_dense::map<decl_id, decl_state> members{};
    // An interface default method's instance for this target, by method index
    ankerl::unordered_dense::map<u32, operand> defaults{};
    // The vtable a `dyn` of the interface uses for this target, once one was made
    stdx::option<std::string> vtable{};
    // A frozen analysis made it, so an analysis layered over that one must not write it
    bool sealed{false};
};

// What a bounded-body check knows of a stand-in for a where-bounded type parameter
struct stand_in_info {
    gsl::not_null<const unit*> owner;
    // The generic being checked, as messages name it
    std::string_view generic;
    // Its bounds, their requirements included
    std::vector<gsl::not_null<types::type*>> bounds{};
    // The bounds the `where` clause wrote, as notes name them
    std::vector<gsl::not_null<types::type*>> written{};
    // The first `where` item bounding it, which notes point at
    stdx::option<source> bound_at{};
    // An unbounded type parameter, whose uses the check can't judge
    bool dependent{false};
    // The stand-in itself, none for the bounds of a type that only holds one
    stdx::option<const types::type&> type{};
};

// What a stand-in held before a bound was added, so a method's own bounds can be taken back
struct bound_undo {
    gsl::not_null<stand_in_info*> info;
    usize                         bounds;
    usize                         written;
    bool                          had_bound_at;
};

// What a `where` item says of a type built from a stand-in, as `[]T: I`
struct stand_in_fact {
    gsl::not_null<types::type*> subject;
    gsl::not_null<types::type*> iface;
};

// A call a bounded-body check follows into a default helper, whose uses it reports there
struct check_site {
    gsl::not_null<const unit*> u;
    source                     at;
    std::string_view           callee;
};

// One item of a `where` clause as AstGen lowers it
struct where_check {
    gsl::span<const inst_id> subject; // a `bool` condition `bound` with an empty `subject`
    gsl::span<const inst_id> bound;   // an interface type `bound` that `subject` must implement
};

// A function's `where` clause
[[nodiscard]] auto func_where(const module_t& m, inst_id func) -> std::vector<where_check>;
// The interfaces an `impl` return type names, each a type body
[[nodiscard]] auto func_return_bound(const module_t& m, inst_id func)
    -> std::vector<gsl::span<const inst_id>>;
// An impl's `where` clause
[[nodiscard]] auto impl_where(const module_t& m, inst_id impl) -> std::vector<where_check>;
// The flags an impl was lowered with
[[nodiscard]] auto impl_flags(const module_t& m, inst_id impl) -> u32;
// The `impl_decl`s of the derives a nested or local struct, union or enum carries
[[nodiscard]] auto aggregate_derives(const module_t& m, inst_id aggregate) -> std::vector<inst_id>;
// Whether `@[derive(...)]` wrote the impl, or brought it along for another it wrote
[[nodiscard]] auto is_derived(const impl_entry& entry) -> bool;

// `builtin`'s comparison interfaces, from the weakest promise to the strongest
enum class comparison : u8 {
    PARTIAL_EQUATABLE,
    EQUATABLE,
    PARTIAL_COMPARABLE,
    COMPARABLE,
};

// An interface `interface : A + B` requires its implementers to implement too
struct interface_requirement {
    gsl::not_null<types::type*> type;
    // Where the interface names it
    source at;
    // What it was read from, when that names `@This()` and so depends on the implementing type
    gsl::span<const inst_id> per_type{};
};

// What an interface requires of one implementing type
struct required_interfaces {
    std::vector<interface_requirement> found{};
    // Whether one can't even be made for the type, which so doesn't implement the interface
    bool unmet{false};
};

// One method an interface declares, in vtable order
struct interface_method {
    std::string_view name;
    inst_id          func;
    // The closure over the interface's associated items a method that reads them is lowered to
    stdx::option<inst_id>    closure{};
    gsl::span<const inst_id> attrs{};
    // A method without `pub` is sealed, callable only in its interface's module
    ast::access_level access{ast::access_level::EVERYWHERE};
};

// The method of an interface that an impl's own function of the same name meets
struct promised_method {
    gsl::not_null<nominal*> iface;
    interface_method        method;
};

// A function an impl's target declares in its own body, which meets the interface's method
struct body_method {
    gsl::not_null<nominal*> owner;
    decl_id                 decl;
    inst_id                 func;
};

// A negative impl that covers a type, and the interface it says the type never implements
struct denial {
    gsl::not_null<impl_instance*> by;
    gsl::not_null<types::type*>   interface;
};

// Why two impls whose patterns meet never apply to one type: what one asks the other rules out
struct disjoint_proof {
    // The interface one impl's bounds require and the other's types never implement
    gsl::not_null<types::type*> interface;
    // The negative impl that says so, none when one bound is the other's `!I`
    stdx::option<const impl_entry&> by{};
};

struct impl_key {
    gsl::not_null<const impl_entry*>  entry;
    gsl::not_null<const types::type*> target;
    // The interface asked for, when the impl has parameters only the interface fixes
    const types::type* interface{nullptr};

    [[nodiscard]] auto operator==(const impl_key&) const noexcept -> bool = default;
};

struct impl_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const impl_key& key) const noexcept -> u64;
};

// One interface's impls for one type, or the type's inherent impls with no interface
struct impl_group_key {
    gsl::not_null<const types::type*> target;
    stdx::option<const types::type&>  interface{};

    [[nodiscard]] auto operator==(const impl_group_key& other) const noexcept -> bool {
        return target == other.target && interface.raw() == other.interface.raw();
    }
};

struct impl_group_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const impl_group_key& key) const noexcept -> u64;
};

// The two enums an `A || B` merges, in order
struct merge_key {
    gsl::not_null<const types::type*> lhs;
    gsl::not_null<const types::type*> rhs;

    [[nodiscard]] auto operator==(const merge_key&) const noexcept -> bool = default;
};

struct merge_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const merge_key& key) const noexcept -> u64;
};

// A nominal type's instruction and the comptime call it was created in
struct nominal_key {
    u32                    unit;
    inst_id                inst;
    std::vector<ip::index> args;

    [[nodiscard]] auto operator==(const nominal_key&) const noexcept -> bool = default;
};

struct nominal_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const nominal_key& key) const noexcept -> u64;
};

// A declaration that may claim a GIR symbol, which a same-named one in another scope qualifies
struct name_candidate {
    u32     unit;
    decl_id decl;
    // A function or `let mut`, which always has storage, rather than a `const` that may not
    bool certain;
};

// Every name declared where it could claim a symbol, across the program
struct scoped_names {
    ankerl::unordered_dense::map<std::string, std::vector<name_candidate>> candidates;
    // Names a `weak` declaration carries, whose override shares its symbol
    ankerl::unordered_dense::set<std::string> weak;
};

} // namespace ghoti::sema::analysis
