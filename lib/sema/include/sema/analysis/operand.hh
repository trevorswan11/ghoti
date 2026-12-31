#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "gir/function.hh"
#include "gir/instruction.hh"
#include "module/module.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/result.hh" // IWYU pragma: keep
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::sema::analysis {

// One lowered module and the source it came from
struct unit {
    gsl::not_null<mod::module_t*>  source; // mutable since type payloads hold their module
    gsl::not_null<const module_t*> uir;
    u32                            index;
    // Added mid-analysis, as a math kernel is, so its symbols are always qualified
    bool late{false};
    // The prelude's source opened as a file of its own, as an editor does
    bool is_prelude_file{false};
};

struct instance;
struct generic_fn;
struct nominal;

// A function declaration used as a value
struct function_ref {
    gsl::not_null<instance*> fn;
};

// A function with comptime or inferred parameters, which each call instantiates
struct generic_ref {
    gsl::not_null<generic_fn*> fn;
};

// A tagged union's field whose payload address isn't computed yet (read checks tag before it)
struct union_field {
    gir::value       union_address;
    u64              index;
    std::string_view name;
};

// Where a bit-packed field sits in its aggregate's `n`-bit backing integer
struct packed_bits {
    u32 n;
    u32 offset;
    u32 fbits;
    // A field of a packed field, which reads and writes go through, else the backing's address
    stdx::option<u32> parent{};
};

// The known value a temporary of one function was built from
struct built_temp {
    const gir::function* fn;
    ip::index            value;
};

// A compile-time `MemoryOrder` or `AtomicRmwOp` argument, by name and value
struct atomic_choice {
    std::string name;
    u8          value;
    source      at;
};

// A vector's lane, read from and written into the vector loaded where the lane was named
struct vector_lane_at {
    gir::value index;
    gir::value vector;
};

// A field with `@[excludes(...)]`, which every write is checked against
struct ranged_field {
    types::valid_range valid;
    std::string_view   name;
};

// An addressable slot that loads read and stores write
struct place {
    gir::value                  address;
    gsl::not_null<types::type*> pointee;
    bool                        is_mutable;
    stdx::option<union_field>   pending{};
    // A bit-packed field, read and written as bits of its aggregate
    stdx::option<packed_bits> packed{};
    // A vector's lane, read and written through its whole vector
    stdx::option<vector_lane_at> lane{};
    // Reached through a `^align(n)` pointer or `[]align(n)` slice, read and written as `n`-aligned
    stdx::option<types::alignment> alignment{};
    // Reached through a `mut?` pointer or reference, so as mutable as whatever that one resolves to
    bool poly{false};
    // Reached through a pointer, reference or slice, so not stored in the variable it was named by
    bool indirect{false};
    // A field that may not hold every value of its type, so it's never borrowed mutably
    stdx::option<ranged_field> ranged{};
    // A slice's pointer, which is never null
    bool non_null{false};
};

// The index of the field `name` among `names`, none when there is no such field
[[nodiscard]] inline auto index_of(gsl::span<const std::string_view> names, std::string_view name)
    -> stdx::option<usize> {
    const auto found{std::ranges::find(names, name)};
    if (found == names.end()) { return stdx::none; }
    return static_cast<usize>(found - names.begin());
}

// A typed or untyped integer
[[nodiscard]] inline auto is_int_like(const types::type& t) noexcept -> bool {
    return types::is_integer(t.get_kind()) || t.get_kind() == types::type_kind::COMPTIME_INT;
}

[[nodiscard]] inline auto is_bool(const types::type& t) noexcept -> bool {
    return t.get_kind() == types::type_kind::BOOL;
}

// A `packed struct` or `packed union` laid out as one backing integer, not a C one
[[nodiscard]] inline auto is_bit_packed(const types::type& t) -> bool {
    if (const auto st{t.get_data().as_opt<types::struct_t>()}) { return st->is_bit_packed(); }
    if (const auto ut{t.get_data().as_opt<types::union_t>()}) { return ut->is_bit_packed(); }
    return false;
}

// The values a `for` range's counter takes, which let it convert to any integer holding them all
struct value_range {
    big_int lo;
    big_int hi;
};

// A `dyn` call's receiver data and the vtable entry it calls
struct dyn_entry {
    gir::value data;
    gir::value entry;
};

// A runtime merge whose arms are all untyped constants, given a type where it is used
struct merge_ref {
    u32 index;
};

// A module-level `let mut`, which each use reaches through its GIR global's address
struct global_ref {
    std::string_view            symbol;
    gsl::not_null<types::type*> type;
    // Field and element indices to the part of it a module initializer names, of type `type`
    std::vector<u64> path{};
    // False for a `let` that holds a `mut` field: stored like a `let mut`, written only there
    bool is_mutable{true};
};

// One step from a comptime value into one of its elements or fields
struct comptime_step {
    u32                         index;
    gsl::not_null<types::type*> type;
};

// A comptime allocation's slot, a `comptime let mut` or a `let mut` in a comptime body, or an
// element or field within it
struct comptime_place {
    u32                        alloc;
    std::vector<comptime_step> path{};
    // Reached through a compile-time reference, which any analysis may write through
    bool borrowed{false};
    // An immutable binding that holds a `mut` field: only what is under such a field is written
    bool read_only{false};
};

// A run of a compile-time array's elements, which a slice of it views
struct memory_view {
    comptime_place              array;
    u64                         offset;
    u64                         len;
    gsl::not_null<types::type*> elem;
    bool                        is_mutable;
    // The bytes between elements in a byte-addressed block, where `offset` counts bytes
    u64 stride{0};
};

// An immutable runtime value kept in a slot, read by loading it and addressed where it lies
struct slot_value {
    gir::value                  address;
    gsl::not_null<types::type*> type;
    // A parameter the body assigns to, whose slot stores may write
    bool is_mutable{false};
    // A `for` range capture with known bounds
    stdx::option<value_range> range{};
    // A comptime parameter's value, which compile-time reads see instead of the slot
    stdx::option<ip::index> known{};
    // An immutable binding spilled only to be addressed, whose value reads use directly
    stdx::option<gir::value> origin{};
    // An immutable binding of a constant global's value
    bool global_value{false};
    // The known value of a binding built at runtime, which only vector conversions read
    stdx::option<ip::index> built{};
};

// An untyped `.{ ... }` literal, which takes the type it is coerced to
struct anon_init {
    inst_id inst;
};

// An untyped `.name`, which names a variant of the enum it is coerced to
struct enum_literal {
    inst_id inst;
    // The `ip::enum_value` holding its name, when it was bound to an untyped comptime parameter
    stdx::option<ip::index> named{};
};

// `.name(args)`, a call of the member of the type it is coerced to
struct implicit_call {
    inst_id inst;
};

// `.name(args)?` or `!`, whose call is of the member of the payload type it is coerced to
struct implicit_unwrap {
    inst_id inst;
    inst_id call;
};

// A module-level aggregate `const`, which runtime code reads through its GIR global
struct global_const {
    std::string_view            symbol;
    gsl::not_null<types::type*> type;
    ip::index                   value;
};

// An imported module, which only names its declarations
struct module_ref {
    gsl::not_null<const unit*> target;
    // The name the module was reached through, for diagnostics
    std::string_view name;
};

// A one-argument cast, whose target is the type it is used as: `let x: u8 = @intCast(y)`
struct cast_ref {
    inst_id inst;
    // For a call whose leading `comptime` arguments that type gives, its place among those waiting
    stdx::option<u32> waiting{};
};

// `&.{ ... }`, an array literal whose element type comes from the slice it is used as
struct slice_literal {
    inst_id init;
};

// The `from` of both `From(Feet)` and `From(Inch)`, which arguments or a function type pick one of
struct method_set {
    gsl::not_null<types::type*>                  owner;
    std::string_view                             name;
    gsl::span<const gsl::not_null<types::type*>> interfaces;
    // Whether an impl whose parameters only its interface fixes gives one too
    bool open{false};
};

// A pack parameter's values, held by the analysis that bound them
struct pack_ref {
    u32 index;
};

// What analyzing an instruction yields
using operand = stdx::variant<ip::index,       // a comptime value
                              gir::value,      // a runtime value
                              function_ref,    // a function
                              generic_ref,     // a generic function
                              place,           // an addressable place
                              merge_ref,       // a pending merge of untyped branch values
                              global_ref,      // a module-level `let mut`
                              comptime_place,  // a place in a comptime allocation
                              slot_value,      // a value held in a slot
                              anon_init,       // an untyped `.{ ... }` literal
                              enum_literal,    // an untyped `.name` literal
                              global_const,    // a module-level aggregate `const`
                              module_ref,      // an imported module
                              cast_ref,        // a cast waiting for its target type
                              pack_ref,        // a pack parameter's values
                              implicit_call,   // a `.name(args)` waiting for its type
                              implicit_unwrap, // a `.name(args)?` waiting for its payload type
                              slice_literal,   // a `&.{ ... }` waiting for its slice type
                              method_set>;     // a method its arguments pick the impl of

} // namespace ghoti::sema::analysis
