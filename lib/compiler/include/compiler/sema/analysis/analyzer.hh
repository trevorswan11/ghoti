#pragma once

#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/gir/builder.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/gir/semantics.hh"
#include "compiler/ip/index.hh"
#include "compiler/ip/pool.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/alignment.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/nominal.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/pattern.hh"
#include "compiler/sema/side_tables.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/syntax/builtins.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"

namespace ghoti::sema::analysis {

// The result of analyzing a body: the value it yields, or none when control left it
struct flow {
    stdx::option<operand> yielded;
};

// A check's failure path, where its message was computed: none where computing it left the path
struct failure_path {
    gir::segment_id          pass;
    stdx::option<gir::value> message;
};

enum class op_class : u8 {
    ARITHMETIC,
    BITWISE,
    SHIFT,
    EQUALITY,
    ORDERING,
};

// What a binary operator tag lowers to
struct binary_info {
    gir::instruction_kind kind;
    op_class              cls;
    bool                  wrapping{false};
    bool                  saturating{false};
};

// A break or a fallthrough reaching a merge: where it left from and what it carried
struct unrolled_loop {
    inst_id inst;
    u32     runtime_depth;
    usize   targets;
};

struct incoming {
    gir::segment_id seg;
    operand         value;
    source          src;
};

// An interface and the associated types a `dyn` or bound writes for it
struct bound_interface {
    using binding = std::pair<std::string_view, gsl::not_null<sema::type*>>;

    gsl::not_null<sema::type*> iface;
    std::vector<binding>       bindings{};
};

class definedness;

// Analyzes one body: a function's runtime body, or a comptime body such as a declaration's value
class analyzer {
  private:
    // The first item of a `where` clause an analysis doesn't satisfy
    struct where_failure {
        usize index;
        // As a message names it: `'f32: builtin.Comparable'`, or "its `where` condition"
        std::string item;
        // Where the clause writes the item
        source at;
        // What the subject implements of what the item requires, when it has part of it
        stdx::option<std::string> close{};
        // The type that didn't implement the bound, for a `Type: Interface` item
        stdx::option<sema::type&> subject{};
    };

  public:
    // A comptime analyzer, with no GIR function. `declaring` names the declaration whose value
    // it computes, which a `func` there declares
    analyzer(compilation&          comp,
             const unit&           u,
             stdx::option<decl_id> declaring = stdx::none) noexcept;
    // A runtime analyzer for `fn`'s body
    analyzer(compilation& comp, const unit& u, instance& fn, gir::function& gir_fn) noexcept;
    // A compile-time call of `fn`
    analyzer(compilation& comp, const unit& u, instance& fn) noexcept;
    ~analyzer();
    MAKE_PINNED(analyzer);

    // A comptime body's yielded value
    [[nodiscard]] auto eval_comptime(gsl::span<const inst_id> body) -> result<operand>;
    // `body` analyzed into a function no one emits, so nothing in it runs
    [[nodiscard]] auto analyze_unemitted(gsl::span<const inst_id> body) -> result<flow>;
    // The top-level statement this analysis checks, which a function literal in it is declared by
    auto checking_statement(decl_id decl) -> void { statement_.emplace(decl); }

    // (where.cc)
    // The first item of `items` this analysis, with its parameters bound, doesn't satisfy
    [[nodiscard]] auto failed_where_item(gsl::span<const where_check> items)
        -> result<stdx::option<where_failure>>;
    // The types a `where` item's subject names: one, or each of a pack's as `Ts...` does
    [[nodiscard]] auto where_subjects(gsl::span<const inst_id> subject, const source& at)
        -> result<std::vector<gsl::not_null<sema::type*>>>;
    // The failure of `subject: iface`, as the `index` item of a `where` clause
    [[nodiscard]] auto
    unmet_bound(usize index, sema::type& subject, sema::type& iface, const source& at)
        -> result<stdx::option<where_failure>>;
    // A `test` block's body, which passes when it reaches its end
    [[nodiscard]] auto analyze_test(gsl::span<const inst_id> body) -> result<void>;
    // Runs the function's body at compile time on arguments of its parameter types
    [[nodiscard]] auto eval_call(gsl::span<const ip::index> args) -> result<operand>;
    // A type body's denoted type
    // A local generic's type as written, whatever a call binds left `auto`
    [[nodiscard]] auto local_generic_signature(inst_id func, gsl::span<const ref> captured)
        -> result<gsl::not_null<sema::type*>>;
    [[nodiscard]] auto eval_type(gsl::span<const inst_id> body, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // A parameter or return type, which may ask a runtime parameter's type but not its value
    [[nodiscard]] auto signature_type(gsl::span<const inst_id> body, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // A `@[naked]` body holds only inline assembly
    [[nodiscard]] auto check_naked_body() -> result<void>;
    // Analyzes the function's parameters and body into its GIR function
    [[nodiscard]] auto analyze_function() -> result<void>;
    // Analyzes a bounded generic's body over stand-ins for its where-bounded type parameters
    [[nodiscard]] auto check_bounded_body(generic_fn& g) -> result<void>;
    // Analyzes one instruction, as a body reaching it would
    [[nodiscard]] auto analyze_one(inst_id inst) -> result<operand> { return analyze_inst(inst); }
    // Reports a `Ctor(auto)` pattern in a type that stores a value, behind views or not
    [[nodiscard]] auto reject_pattern(const sema::type& type, const source& src) -> result<void>;
    // Reports a `let` of a type whose values hold `type`s, which only exist at compile time
    [[nodiscard]] auto reject_type_holding(const sema::type& type, const source& src)
        -> result<void>;
    // Reports a compile-time value that is a type where a loop iterates or reads its items
    [[nodiscard]] auto reject_type_iterable(ip::index known, const source& src) -> result<void>;
    // Reports a C boundary passing an aggregate by value on a target with no C ABI model
    [[nodiscard]] auto check_c_abi_model(const sema::type& fn_type, const source& src)
        -> result<void>;
    // Whether the target has x87's native 80-bit float, which C's `long double` maps to
    [[nodiscard]] auto native_f80() const -> bool;
    // Reports an `extern` declaration's type carrying a number C has no type for
    [[nodiscard]] auto check_extern_scalars(const sema::type& type, const source& src)
        -> result<void>;
    [[nodiscard]] auto check_extern_field(const sema::type& type,
                                          std::string_view  kind,
                                          std::string_view  name,
                                          const source&     src) -> result<void>;
    // Reports an interface or bare `dyn`, which no storage can hold by value
    [[nodiscard]] auto check_storable(const sema::type& type, const source& src) -> result<void>;
    // Reports storage of `noreturn`, which has no values, also as an array's elements
    [[nodiscard]] auto check_inhabited(const sema::type& type, const source& src) -> result<void>;
    // Whether `r` spells a reference type itself, rather than naming one through a parameter
    [[nodiscard]] auto writes_reference(ref r) const -> bool;
    // Whether a type implements `builtin.Rewrappable`, so a failure can be returned as one
    [[nodiscard]] auto is_rewrappable(sema::type& type, const source& src) -> result<bool>;
    // Whether a type implements `builtin.Unwrappable`, so a value of it can be tested for a failure
    [[nodiscard]] auto is_unwrappable(sema::type& type, const source& src) -> result<bool>;
    // Reports a function-only attribute on an interface member that has no body
    auto check_bodyless_attributes(gsl::span<const inst_id> attrs) -> void;
    // Reports `mut?` outside a function's parameters, result, and locals
    [[nodiscard]] auto check_unpolymorphic(const sema::type& type, const source& src)
        -> result<void>;
    // Reports a reference as an array or slice element
    [[nodiscard]] auto check_element(const sema::type& type, const source& src) -> result<void>;
    // Reports a `@[flatten]` on a field whose type has no named fields to reach
    [[nodiscard]] auto check_flattened_field(sema::type&      field,
                                             std::string_view name,
                                             bool             in_bit_packed,
                                             const source&    src) -> result<void>;
    // Every name `type`'s `@[flatten]` fields make reachable from it
    auto promoted_names(sema::type& type, std::vector<std::string_view>& out) -> void;
    // Reports a name a `@[flatten]` field brings in that `type` already has
    [[nodiscard]] auto check_promoted_names(sema::type& type, const source& src) -> result<void>;
    // The `@[flatten]` field through which `name` is reached, when `type` has no such field
    [[nodiscard]] auto promoted_hop(sema::type& type, std::string_view name, const source& src)
        -> result<stdx::option<usize>>;
    // Reports an `opaque` where a size is needed, `use` finishing "so it can't be ..."
    [[nodiscard]] auto check_sized(const sema::type& type, std::string_view use, const source& src)
        -> result<void>;
    // Reports an `opaque` passed or returned by value
    [[nodiscard]] auto check_passable(const sema::type& type, const source& src) -> result<void>;
    // Reports a vector in an `extern` type that has no C ABI
    [[nodiscard]] auto check_extern_type(const sema::type& type, const source& src) -> result<void>;
    // Analyzes a body only to collect the types its `return`s give, for an inferred return type
    [[nodiscard]] auto collect_returns() -> std::vector<gsl::not_null<sema::type*>>;
    // Binds a comptime parameter of a runtime body, giving an aggregate a slot runtime reads use
    [[nodiscard]] auto bind_comptime_param(inst_id param, ip::index value) -> result<void>;
    // Binds a `comptime` pack to its known values
    auto bind_comptime_pack(inst_id param, gsl::span<const ip::index> values) -> void;
    // Binds a runtime pack for a signature, whose elements' types are known but not their values
    auto bind_placeholder_pack(inst_id param, gsl::span<const gsl::not_null<sema::type*>> types)
        -> void;
    // A module-level declaration's value, emitting its GIR global when it has one
    [[nodiscard]] auto analyze_decl(decl_id decl) -> result<operand>;
    [[nodiscard]] auto decl_value(decl_id decl) -> result<operand>;
    // A module-level `comptime let mut`, a compile-time allocation of its own
    [[nodiscard]] auto comptime_global(const decl& d, const source& src) -> result<operand>;
    // The alignment a local's attributes give its slot
    [[nodiscard]] auto local_alignment(gsl::span<const inst_id> attrs)
        -> result<stdx::option<sema::alignment>>;
    // A global the linker provides, declared with its type alone
    [[nodiscard]] auto declare_extern_global(decl_id decl, sema::type& type) -> result<operand>;
    // Resolves a nominal type's fields, or an enum's values
    [[nodiscard]] auto resolve_fields(nominal& n) -> result<void>;
    // Folds an attribute list into what codegen reads, checking each against `site`
    [[nodiscard]] auto fold_attributes(gsl::span<const inst_id> body, const attribute_site& site)
        -> result<sema::resolved_attributes>;
    // The `@branchHint` a body starts with, looking into a leading block
    [[nodiscard]] auto hint_inst_of(gsl::span<const inst_id> body) const -> stdx::option<inst_id>;
    [[nodiscard]] auto branch_hint_of(gsl::span<const inst_id> body) const
        -> stdx::option<ast::branch_hint>;

    // The comptime value of `op`, none when it is only known at runtime
    [[nodiscard]] auto comptime_value(const operand& op) const -> stdx::option<ip::index>;
    [[nodiscard]] auto type_of(const operand& op) -> sema::type&;
    [[nodiscard]] auto denoted_type(const operand& op, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // Binds a parameter of the signature this analyzer evaluates
    auto bind(inst_id param, operand value) -> void;
    // Analyzes one instruction of a signature body that isn't a parameter
    [[nodiscard]] auto prepare(inst_id inst) -> result<void>;
    // The operand a signature's instruction produced
    [[nodiscard]] auto value_of(ref r, const source& src) -> result<operand>;
    // Analyzes what follows as declared in `n`'s namespace, reading its captures
    auto enter(nominal& n) -> void;
    // Analyzes what follows reading `member`'s captures, in its type's namespace
    auto enter(const member_context& member) -> void;

    // Generators (generators.cc)
    // Analyzes a `gen fn`'s body to suspend at each `yield`, taking its frame and the flag first
    auto generate(generator_info& gen) noexcept -> void { generating_ = gen; }
    // Evaluates a frame's body at compile time, suspending at each `yield` and pending `.await`
    auto enter_frame(generator_info& gen, stdx::option<ip::index> context) noexcept -> void {
        generating_    = gen;
        frame_body_    = true;
        frame_context_ = context;
    }
    // What a compile-time frame hands back once its body ends with `output`
    [[nodiscard]] auto finished_frame(generator_info& gen,
                                      result<operand> output,
                                      const source&   src) -> result<operand>;
    // What a compile-time frame that ended earlier hands back
    [[nodiscard]] auto ended_frame(generator_info& gen, const source& src) -> result<operand>;
    // `builtin.Option(held)`
    [[nodiscard]] auto option_type(sema::type& held, const source& src)
        -> result<gsl::not_null<sema::type*>> {
        return option_of(held, src);
    }
    // The prelude's type constructor `ctor_name` applied to `args`, as `Poll(T)`
    [[nodiscard]] auto prelude_instance(std::string_view                                  ctor_name,
                                        std::initializer_list<gsl::not_null<sema::type*>> args,
                                        const source& src) -> result<gsl::not_null<sema::type*>>;

  private:
    // A break or repeat destination, and what reaches its merge
    struct target {
        inst_id                       inst;
        stdx::option<gir::segment_id> exit;
        stdx::option<gir::segment_id> repeat;
        std::vector<incoming>         arrivals;
    };

    // An operator applied to an untyped merge, run once the merge takes its type
    struct merge_op {
        binary_info info;
        operand     other;
        bool        merge_left;
    };

    // Arms that all carry untyped constants, waiting for a use to type them
    struct pending_merge {
        gir::segment_id          seg;
        std::vector<incoming>    arrivals;
        stdx::option<gir::value> materialized;
        std::vector<merge_op>    ops{};
    };

    // A comptime `break`, `continue` or `return` unwinding to what consumes it
    struct jump {
        enum class kind : u8 {
            BREAK,
            REPEAT,
            RETURN,
        };
        kind                  what;
        stdx::option<inst_id> target;
        stdx::option<operand> value;
        // The `break` taking it
        stdx::option<inst_id> from{};
    };

    // A `for` range's bounds once resolved
    struct range_operands {
        stdx::option<operand> lo;
        stdx::option<operand> hi;
        bool                  lo_is_literal{false};
    };

    // One `for` iterable while its loop is emitted: a range's counter, or an index into a container
    struct iterable {
        bool                       is_range;
        bool                       inclusive;
        bool                       open_upper;
        gir::value                 counter;
        gsl::not_null<sema::type*> elem;
        gir::value                 end;
        stdx::option<gir::value>   descending;
        gir::value                 container;
        bool                       is_slice;
        stdx::option<value_range>  values{};
    };

    // A method's `self` argument, and the mutability of the object it came from
    struct receiver_arg {
        operand                                value;
        sema::types::mut::mutability_modifiers mut;
        // The method may write the variable the receiver is stored in, not just what it points at
        bool writes_variable{false};
    };

    // One `match` arm as its UIR lists it
    struct match_arm {
        gsl::span<const ref> patterns;
        // Holds the `bind` of each name the patterns capture
        gsl::span<const inst_id> pattern_body;
        gsl::span<const inst_id> guard;
        gsl::span<const inst_id> body;
        // One value's copy of an `unroll |x|` arm, naming `x` as a constant when it has no payload
        bool                    unrolled{false};
        stdx::option<ip::index> unrolled_value{};
        std::string_view        unrolled_name{};
    };

    // A name a `match` arm binds, held in its own slot
    struct capture_slot {
        std::string_view           name;
        gsl::not_null<sema::type*> type;
        gir::value                 address;
        bool                       is_void;
        // A `&v` or `^v` capture holds the address of what it names
        bool is_alias;
        // A destructuring's name, declared again from its path after the match, so never stored
        bool is_unread{false};
    };

    // Where a `&v` or `^v` capture's value is reached
    struct capture_access {
        bool is_const;
        // A temporary's copy can't be captured by mutable reference
        bool is_addressable;
        // Reached through a `mut?` reference
        bool is_poly;
    };

    // A value a `match` takes apart, one of several when it lists them
    struct match_subject {
        ref     operand_ref;
        operand given;
        // Read through a compile-time reference, unlike `given`
        operand                    scrutinee;
        gsl::not_null<sema::type*> type;
        bool                       through_ref;
        // Whether a `&mut` pattern can reach it, when it is reached through a reference
        stdx::option<bool> ref_mutable;
        source             src;
        std::string_view   name{};
    };

    // Each alternative's binding names, sorted, with the types they bind
    using arm_signature = std::vector<std::pair<std::string_view, gsl::not_null<sema::type*>>>;

    // Where a runtime `match` takes its scrutinee apart
    struct match_root {
        gir::value     address;
        capture_access access;
    };

    // Compile-time memory a pattern takes apart, which its `&v` and `^v` captures alias
    struct comptime_alias {
        comptime_place place;
        capture_access access;
    };

    // The names a `for` body binds and how, by the iterable each comes from
    struct for_captures {
        gsl::span<const stdx::option<inst_id>> binds;
        gsl::span<const ast::type_modifier>    modifiers;
    };

    // What a type's `builtin.Unwrappable` impl gives `?` and `!`
    struct unwrap_shape {
        gsl::not_null<impl_instance*> applied;
        gsl::not_null<sema::type*>    output;
        gsl::not_null<sema::type*>    residual;
    };

    // A `Flow` known at compile time: whether it breaks, and the reference or residual it holds
    struct known_flow {
        bool                    is_break;
        stdx::option<ip::index> payload;
    };

    // The `Flow` that `branch` returned, spilled, and whether it breaks
    struct flow_result {
        gir::value slot;
        gir::value is_break;
        // Where the operand lives, which a capture by reference is checked against
        bool is_const;
        bool is_poly;
        // Set at compile time, where nothing is spilled
        stdx::option<known_flow> known{};
    };

    // A returned value's `Flow`, none when its type can't fail
    struct returned_failure {
        flow_result  flow;
        unwrap_shape shape;
    };

    // A `?` whose failure body is being analyzed
    struct propagation {
        flow_result                  flow;
        unwrap_shape                 shape;
        stdx::option<impl_instance&> rewrap;
        gsl::not_null<sema::type*>   from;
        stdx::option<operand>        rewrapped{};
        // In a `test` block, the residual fails the test with this message
        stdx::option<std::string> test_failure{};
    };

    // A runtime `match` while its decision tree is emitted
    struct match_lowering {
        const sema::pattern::decision_tree& tree;
        const std::vector<match_arm>&       arms;
        // One per value a match lists
        std::vector<gir::value>                    roots;
        std::vector<stdx::option<gir::segment_id>> bodies;
        std::vector<std::vector<capture_slot>>     slots;
        source                                     src;
    };

    // Where a value is converted to a known type, which names the mismatch when it can't be
    struct use_site {
        enum class kind : u8 {
            STORE,
            RETURN,
            ARGUMENT,
        };
        kind             what;
        usize            arg_index{0};
        std::string_view callee{};
        // The instruction that computed the value, which an integer conversion may fold
        stdx::option<ref> from{};
        // A `let` or `return` does but an operand of another operator doesn't
        bool computes_in_target{false};
    };

    struct local_address {
        inst_id          binding; // Binding where the expression starts from
        std::vector<u64> path;    // The fields and consts leading to `binding`
    };

    // Comptime values captured from the enclosing body, and which ones hold a pack as an array
    struct captured {
        std::vector<ip::index> values;
        std::vector<u32>       packs;
    };

  private:
    // Names a local generic for the binding that holds it, which its instances are reported by
    auto name_local_generic(const operand& value, std::string_view name) -> void;
    // Names the runtime local `bound` holds as the source variable `name`, for a debugger
    auto name_variable(const operand& bound, std::string_view name, const source& src) -> void;
    // The object a `dyn` built at compile time keeps, none for any other value
    [[nodiscard]] auto comptime_dyn_object(const operand& op) -> stdx::option<ip::index>;
    // A compile-time `dyn`'s object and vtable as the runtime fat pointer
    [[nodiscard]] auto runtime_dyn(const ip::dyn_value& dyn, sema::type& type, const source& src)
        -> result<gir::value>;
    // The vtable in `slot` of a compile-time `dyn` over a global, which names its own table
    [[nodiscard]] auto comptime_dyn_table(const operand& op, u64 slot) -> stdx::option<std::string>;
    // `{ data, vtable }` as a value of the `dyn` reference or pointer `target`
    [[nodiscard]] auto fat_dyn(const gir::value& data, std::string_view vtable, sema::type& target)
        -> gir::value;
    // `{ data, table }` with a vtable address already loaded
    [[nodiscard]] auto
    fat_dyn_with(const gir::value& data, const gir::value& table, sema::type& target) -> gir::value;
    // Upcasts `object` along `path`, reading each next vtable from the slot past its methods
    [[nodiscard]] auto upcast_dyn(const operand&         object,
                                  gsl::span<const usize> path,
                                  const source&          src) -> result<operand>;
    // The `dyn` ref or ptr of `iface` that a `dyn` of `from` like `object_type` upcasts to
    [[nodiscard]] auto
    super_dyn_type(sema::type& object_type, sema::type& from, sema::type& iface, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // Instructions
    [[nodiscard]] auto analyze_body(gsl::span<const inst_id> body) -> result<flow>;
    [[nodiscard]] auto tested_call(inst_id inst) -> result<operand>;
    // Whether every operand of `inst` was already known when it was analyzed
    [[nodiscard]] auto operands_known(inst_id inst) const -> bool;
    // Whether running `r` again would run a call, or read an address's number
    [[nodiscard]] auto reaches_call(ref r) const -> bool;
    [[nodiscard]] auto analyze_inst(inst_id inst) -> result<operand>;
    [[nodiscard]] auto resolve(ref r, const source& src) -> result<operand>;
    [[nodiscard]] auto resolve_value(ref r, const source& src) -> result<operand>;
    [[nodiscard]] auto resolve_type(ref r, const source& src) -> result<gsl::not_null<sema::type*>>;
    [[nodiscard]] auto well_known_operand(well_known w) -> operand;

    // Literals and types (types.cc)
    [[nodiscard]] auto analyze_int_value(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_int_lit(inst_id inst) -> result<operand>;
    [[nodiscard]] auto
    negated_to_fit(inst_id inst, const big_int& value, const sema::type& type) const -> bool;
    [[nodiscard]] auto analyze_float_lit(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_int_type(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_func(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_capture(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_closure(inst_id inst) -> result<operand>;
    // What a function this analyzer declares sees of the type around it
    [[nodiscard]] auto member_context_here() -> member_context;
    // Whether the declaration's value is a closure of `func`, which declares it instead
    [[nodiscard]] auto closure_declares(inst_id func) const -> bool;
    // A literal after the first in one module-level declaration, as a function of its own
    [[nodiscard]] auto declare_further_literal(inst_id func, member_context member)
        -> result<operand>;
    // The declaration a module-level literal takes, recorded for the literals after it
    [[nodiscard]] auto take_declaring() -> decl_id;
    // The `let` or `const` whose initializer is `value`
    [[nodiscard]] auto binder_of(inst_id value) const -> stdx::option<inst_id>;
    // The name the `let` right after a function literal binds it to
    [[nodiscard]] auto binding_name_of(inst_id value) const -> std::string_view;
    // Whether a closure right after the function literal `func` wraps it
    [[nodiscard]] auto wrapping_closure(inst_id func) const -> bool;
    // A function literal of a runtime body, with the compile-time values its captures read
    [[nodiscard]] auto
    local_function(inst_id                                             func,
                   std::vector<ip::index>                              captures,
                   stdx::option<u32>                                   self_slot   = stdx::none,
                   std::vector<std::pair<u32, std::vector<ip::index>>> known_packs = {})
        -> result<operand>;
    // Whether a capture's source is the binding the literal initializes, not analyzed yet
    [[nodiscard]] auto names_itself(stdx::option<inst_id> from) const -> bool;
    // A closure that only runs at compile time
    [[nodiscard]] auto comptime_closure(inst_id inst) -> result<operand>;
    // A closure of a runtime body, its environment built here
    [[nodiscard]] auto local_closure(inst_id inst) -> result<operand>;
    // Tracks a generic instance's first call site for errors and enforces recursion limits
    [[nodiscard]] auto note_made_at(generic_fn& g, instance& made, const source& src)
        -> result<void>;
    // A closure's value: its environment, built here or known at compile time
    [[nodiscard]] auto closure_value(inst_id inst) -> result<operand>;
    // The value a capture slot the body reads elsewhere holds in `captures`
    [[nodiscard]] auto capture_placeholder() -> ip::index;
    // A closure's environment built from what it stores
    [[nodiscard]] auto build_environment(const closure_env& env, gsl::span<const gir::value> stored)
        -> gir::value;
    // Reads a closure body's captures from its environment parameter
    auto bind_environment(const closure_env& env, const gir::value& self) -> void;
    // Whether a binding declared `declared` may name the function `fn` itself
    [[nodiscard]] auto names_function(const function_ref& fn, sema::type& declared) -> bool;
    // Runs `call` the way a `@call` modifier asks
    [[nodiscard]] auto with_modifier(stdx::option<ref>                       modifier,
                                     const source&                           src,
                                     const std::function<result<operand>()>& call)
        -> result<operand>;
    [[nodiscard]] auto field_call_unmodified(inst_id              inst,
                                             ref                  object_ref,
                                             std::string_view     name,
                                             gsl::span<const ref> args,
                                             gsl::span<const u32> pack_mask) -> result<operand>;
    // Reports a closure body called with a runtime environment when it must run at compile time
    [[nodiscard]] auto require_runtime_body(const instance& body, const source& src)
        -> result<void>;
    // A call of a closure's `.thunk`, its environment the first argument
    [[nodiscard]] auto call_thunk(instance& body, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The address of the closure `op` is, spilled when it has none
    [[nodiscard]] auto closure_address(const operand& op, const source& src) -> result<gir::value>;
    [[nodiscard]] auto call_closure(const operand&       callee,
                                    instance&            body,
                                    gsl::span<const ref> args,
                                    const source&        src) -> result<operand>;

    // Methods (members.cc)
    // The `self` argument a method takes from its object
    [[nodiscard]] auto receiver(ast::type_modifier::modifier how,
                                sema::type&                  self_type,
                                ref                          object_ref,
                                const source&                src) -> result<receiver_arg>;
    // The pointer to `receiver` a pointer to a pointer reads down to, none for any other object
    [[nodiscard]] auto inner_pointer(ref object_ref, sema::type& receiver, const source& src)
        -> result<stdx::option<operand>>;
    // The compile-time memory an object lies in, or that its compile-time address names
    [[nodiscard]] auto memory_receiver(ref object_ref, const source& src)
        -> result<stdx::option<comptime_place>>;
    // The modifier a method's `self` parameter is written with, none for a plain function
    [[nodiscard]] auto self_modifier_of(const unit& u, inst_id func) const
        -> stdx::option<ast::type_modifier::modifier>;
    // The type whose methods an object's calls reach, through one pointer or reference
    [[nodiscard]] auto receiver_type(const operand& object) -> stdx::option<sema::type&>;
    // A type's `mut?` views resolved to one call's mutability
    [[nodiscard]] auto with_mutability(sema::type&                            type,
                                       sema::types::mut::mutability_modifiers mut,
                                       const source&                          src,
                                       u32 depth = 0) -> result<gsl::not_null<sema::type*>>;
    // Reports the stale captures lowering found for the call being analyzed, if it writes
    auto report_receiver_writes(const receiver_arg& self) -> void;
    // Records that the call being analyzed borrows `arg` for a `&T` parameter, copying nothing
    auto note_borrowed_argument(ref arg) -> void {
        if (calling_) { borrowed_args_.insert(borrowed_key(*calling_, arg)); }
    }
    [[nodiscard]] static auto borrowed_key(inst_id call, ref arg) noexcept -> u64 {
        return (u64{std::to_underlying(call)} << 32U) | std::to_underlying(arg);
    }
    // Reports by-value reads of locals that hold no value on some path to the read
    auto check_definedness(gsl::span<const inst_id> body, bool evaluated = false) -> void;
    // Why an evaluation of `body` that needed runtime failed: a read of a local holding no value
    [[nodiscard]] auto explain_failed_eval(gsl::span<const inst_id> body, stop why) -> stop;
    // A `mut?` call's result, its `mut?` views resolved to `mut`'s
    [[nodiscard]] auto resolve_poly_result(const operand&                         called,
                                           sema::types::mut::mutability_modifiers mut,
                                           const source& src) -> result<operand>;
    // The mutability of an object a method reaches through a pointer or reference
    [[nodiscard]] static auto place_mutability(const place& base, const place& object)
        -> sema::types::mut::mutability_modifiers;
    // `object.name(args)`, or only the `name` of `object`'s impl of `through` when given
    [[nodiscard]] auto call_method(sema::type&               owner,
                                   ref                       object_ref,
                                   std::string_view          name,
                                   gsl::span<const ref>      args,
                                   gsl::span<const u32>      pack_mask,
                                   const source&             src,
                                   stdx::option<sema::type&> through = {}) -> result<operand>;
    // `I.name(object, args)`, the `name` of `object`'s impl of the interface `I`
    [[nodiscard]] auto call_through_interface(sema::type&          iface,
                                              inst_id              inst,
                                              std::string_view     name,
                                              gsl::span<const ref> args,
                                              gsl::span<const u32> pack_mask,
                                              const source&        src) -> result<operand>;
    // A call of `I.f` as a value, which goes to the `f` of the receiver's impl of `I`
    [[nodiscard]] auto call_dispatched(generic_fn& g, std::vector<call_arg> args, const source& src)
        -> result<operand>;
    // The interface a `dyn` object, or a pointer or reference to one, is erased to
    [[nodiscard]] auto dyn_interface(sema::type& t) -> stdx::option<sema::type&>;
    // Whether `owner` has `name` itself or from an impl the type alone picks
    [[nodiscard]] auto has_direct_member(sema::type& owner, std::string_view name) -> result<bool>;
    // `.tag(x)` as the variant `tag` of the tagged union `target`, none when `tag` isn't a field
    [[nodiscard]] auto variant_call(sema::type&          target,
                                    std::string_view     name,
                                    gsl::span<const ref> args,
                                    const source&        call_src,
                                    const source&        name_src) -> result<stdx::option<operand>>;
    // The field call `inst` through the impl whose interface its expected type `wanted` fixes
    [[nodiscard]] auto call_by_result(inst_id inst, sema::type& wanted, const source& src)
        -> result<operand>;
    // The `name` member of `owner`'s impl of `iface`
    [[nodiscard]] auto interface_member_of(sema::type&      owner,
                                           sema::type&      iface,
                                           std::string_view name,
                                           const source&    src) -> result<operand>;
    // A call's arguments with each `rest...` spread into the pack's values
    [[nodiscard]] auto expanded_args(gsl::span<const ref> args,
                                     gsl::span<const u32> pack_mask,
                                     const source&        src) -> result<std::vector<call_arg>>;
    // The interface wrapper an impl inherits for a call of `name` leaving defaults off
    [[nodiscard]] auto interface_wrapper(sema::type&               owner,
                                         std::string_view          name,
                                         usize                     written,
                                         const source&             src,
                                         stdx::option<sema::type&> through = {})
        -> result<stdx::option<instance&>>;
    // `^T`, `&T` and `[]T`
    [[nodiscard]] auto analyze_elem_type(inst_id inst, tag t) -> result<operand>;
    [[nodiscard]] auto analyze_array_type(inst_id inst) -> result<operand>;
    // Resolves an anonymous element type written in a slice or array, which nothing else resolves
    auto resolve_anonymous_element(sema::type& elem, const source& src) -> result<void>;
    [[nodiscard]] auto analyze_fn_type(inst_id inst) -> result<operand>;
    // `struct { T0, T1 }`, a pack spread as its last element giving one element per pack value
    [[nodiscard]] auto analyze_tuple_type(inst_id inst) -> result<operand>;
    // The tuple of `elements`, each checked as a field is
    [[nodiscard]] auto tuple_type(gsl::span<const gsl::not_null<sema::type*>> elements,
                                  bool                                        is_extern,
                                  const source& src) -> result<gsl::not_null<sema::type*>>;
    // The anonymous struct of `fields` named `names`, each checked as a field is
    [[nodiscard]] auto anonymous_struct_type(gsl::span<const std::string_view>           names,
                                             gsl::span<const gsl::not_null<sema::type*>> fields,
                                             const source&                               src)
        -> result<gsl::not_null<sema::type*>>;
    // A tuple's or anonymous struct's field type as it is stored, `label` naming it in errors
    [[nodiscard]] auto
    structural_field(sema::type& type, std::string_view label, bool is_extern, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // Whether `type` holds by value, through arrays and tuples, a type resolving its own fields
    [[nodiscard]] auto holds_resolving(const sema::type& type) -> bool;
    // Resolves the fields of what `type` holds by value, through arrays and tuples
    [[nodiscard]] auto require_held_fields(sema::type& type, const source& src) -> result<void>;
    // An `align(n)`'s `n`, a power of two known at compile time
    [[nodiscard]] auto alignment_of(ref value_ref, const source& src) -> result<sema::alignment>;
    [[nodiscard]] auto checked_alignment(stdx::option<big_int> value, const source& src)
        -> result<sema::alignment>;
    // An array length, which must be known at compile time
    [[nodiscard]] auto array_length(ref len_ref, const source& src) -> result<usize>;

    // Nominal types (aggregates.cc)
    [[nodiscard]] auto analyze_nominal_decl(inst_id inst, sema::type_kind kind) -> result<operand>;
    [[nodiscard]] auto analyze_interface_decl(inst_id inst) -> result<operand>;

    // Vectors (vectors.cc)
    // The vector a value of `type` reads as, directly or through a reference
    [[nodiscard]] auto vector_read(sema::type& type) -> stdx::option<sema::type&>;
    // A known vector's lanes, none when it isn't known
    [[nodiscard]] auto lanes_of(const operand& op, u32 len) -> stdx::option<std::vector<ip::index>>;
    // `@splat` into an array, every element a copy of `scalar`
    [[nodiscard]] auto splat_array(const operand& scalar, sema::type& array, const source& src)
        -> result<operand>;
    // Stores `fill` into every element of the array at `slot` with a runtime loop
    auto fill_array(gir::local_id slot, sema::type& array, const gir::value& fill) -> void;
    // `scalar` in every lane of `vector`
    [[nodiscard]] auto splat(const operand& scalar, sema::type& vector, const source& src)
        -> result<operand>;
    // An operand of a lane operator, a scalar taking every lane
    [[nodiscard]] auto
    vector_operand(const operand& op, sema::type& lane, u32 len, const source& src)
        -> result<operand>;
    // A lane operand at runtime, where a known scalar is splat rather than built lane by lane
    [[nodiscard]] auto runtime_lanes(const operand& given,
                                     const operand& widened,
                                     const source&  src) -> result<gir::value>;
    // A known vector bound at runtime, built where it is bound and still known to lane folds
    [[nodiscard]] auto bind_known_vector(ip::index known, const source& src) -> result<operand>;
    // Records that a value built at runtime is known, for vector folds
    auto remember_built(const gir::value& built, ip::index known) -> void;
    // A known value, or the known value a runtime aggregate or vector was built from
    [[nodiscard]] auto built_value(const operand& op) const -> stdx::option<ip::index>;
    // A conversion into or out of a vector, none when the types don't pair up
    [[nodiscard]] auto
    coerce_vector(const operand& op, const sema::type& from, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // `+`, `-` or `*` of a range capture and an untyped constant, which keeps a range of its own
    [[nodiscard]] auto ranged_arithmetic(const binary_info& info,
                                         const operand&     lhs,
                                         const operand&     rhs,
                                         const source&      src) -> result<stdx::option<operand>>;
    // An operator applied lane by lane
    [[nodiscard]] auto vector_binary(const binary_info& info,
                                     const operand&     lhs,
                                     const operand&     rhs,
                                     const source&      src) -> result<operand>;
    // A read of the lane `index_ref` names
    [[nodiscard]] auto vector_lane(const operand& vector, ref index_ref, const source& src)
        -> result<operand>;
    // A known operand's unary result, none when it doesn't fold
    [[nodiscard]] auto fold_unary(tag t, const operand& value, sema::type& type)
        -> stdx::option<operand>;
    // A unary operator applied lane by lane
    [[nodiscard]] auto vector_unary(tag t, const operand& value, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_reduce(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_select(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_shuffle(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@maskedLoad` from compile-time memory, lane by lane
    [[nodiscard]] auto masked_load_comptime(gsl::span<const operand> given,
                                            sema::type&              lane,
                                            const source&            src) -> result<operand>;
    // `@maskedLoad`, `@maskedStore`, `@gather` and `@scatter`, which touch only the masked lanes
    [[nodiscard]] auto builtin_masked(syntax::builtin_t    which,
                                      gsl::span<const ref> args,
                                      const source&        src) -> result<operand>;
    // A lane builtin's diagnostic, named for the builtin
    [[nodiscard]] auto lane_error(syntax::builtin_t which, std::string message, const source& src)
        -> stdx::err<stop>;

    // `dyn` (dyn.cc)
    [[nodiscard]] auto analyze_dyn_type(inst_id inst) -> result<operand>;
    // `I(Name = T)` in a bound
    [[nodiscard]] auto analyze_bound_type(inst_id inst) -> result<operand>;
    // The interface and bindings of a `dyn_type` or `bound_type`, `what` naming it in errors
    [[nodiscard]] auto assoc_bindings(inst_id inst, std::string_view what)
        -> result<bound_interface>;
    // A pointer or reference to a type that implements the interface as a `&dyn I` or `^dyn I`
    [[nodiscard]] auto coerce_to_dyn(const operand& op, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A method call through a `dyn` object's vtable, none when the object isn't one
    [[nodiscard]] auto call_dyn(inst_id              call,
                                const operand&       object,
                                std::string_view     name,
                                gsl::span<const ref> args,
                                const source&        src) -> result<stdx::option<operand>>;
    // A method call on a stand-in, through its bounds' signatures; none when it isn't one
    [[nodiscard]] auto call_stand_in(const operand&            object,
                                     std::string_view          name,
                                     gsl::span<const ref>      args,
                                     const source&             src,
                                     stdx::option<sema::type&> through = {})
        -> result<stdx::option<operand>>;
    // Reports a field read on a stand-in, which its bounds never give
    [[nodiscard]] auto stand_in_field(sema::type& object, std::string_view name, const source& src)
        -> result<void>;
    // A binary operator with a stand-in operand, none when neither side is one
    [[nodiscard]] auto
    stand_in_binary(tag t, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // Reports a use of a stand-in its bounds don't allow, with a note at the bound and a fix
    [[nodiscard]] auto exceeds_bounds(const sema::type&         stand_in,
                                      std::string               message,
                                      const source&             src,
                                      stdx::option<std::string> needed = stdx::none)
        -> stdx::err<stop>;
    // A runtime value of `type` the check knows nothing about, as a stand-in's method returns
    [[nodiscard]] auto opaque_value(sema::type& type) -> operand;
    // Checks a default wrapper's body over stand-ins, reporting at the call that left defaults off
    [[nodiscard]] auto follow_default_wrapper(generic_fn&     g,
                                              generic_binding binding,
                                              const source&   src) -> result<operand>;
    // Loads a `dyn` receiver's data and vtable entry before the call's arguments are computed
    void prepare_dyn_call(inst_id call);
    [[nodiscard]] auto
    load_dyn_entry(const operand& object, sema::type& dyn, u64 index, const source& src)
        -> result<dyn_entry>;
    // A `dyn` object's `{ data, vtable }` stored in a slot typed by the bare `dyn`
    [[nodiscard]] auto spill_dyn(const operand& object, sema::type& dyn, const source& src)
        -> result<gir::value>;
    // `@dynCast(T, w)` is `w`'s object as an `Option(&T)` holding it when it is a `T`
    [[nodiscard]] auto builtin_dyn_cast(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `target` is `T`, or when `inferred` the type the context wants
    [[nodiscard]] auto dyn_cast_to(sema::type&   target,
                                   bool          inferred,
                                   const source& target_at,
                                   ref           object_ref,
                                   const source& object_at,
                                   const source& src) -> result<operand>;
    // `builtin.Option(held)`
    [[nodiscard]] auto option_of(sema::type& held, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    [[nodiscard]] auto captured_values(inst_id inst, sema::type_kind kind) -> result<captured>;
    // A compile-time pack's values as one array, which a type captures it as
    [[nodiscard]] auto pack_as_array(gsl::span<const operand> elements, const source& src)
        -> result<ip::index>;
    // Reports an array field whose elements are a type still resolving its fields
    // `made`, remembered as a reference a written `&` took when it is a runtime value
    [[nodiscard]] auto noting_written_ref(result<operand> made) -> result<operand>;
    // Whether `op` is a reference a written `&` took in this body
    [[nodiscard]] auto is_written_ref(const operand& op) const -> bool;
    [[nodiscard]] auto reject_resolving_elements(const sema::type& type, const source& src)
        -> result<void>;
    [[nodiscard]] auto resolve_struct(nominal& n) -> result<void>;
    [[nodiscard]] auto resolve_union(nominal& n) -> result<void>;
    [[nodiscard]] auto resolve_enum(nominal& n) -> result<void>;
    // A field's type, an `auto` one taken from its default: `a: auto = 42` is an `i32`
    [[nodiscard]] auto field_type_of(gsl::span<const inst_id>               body,
                                     stdx::option<gsl::span<const inst_id>> default_body,
                                     std::string_view                       name,
                                     const source& src) -> result<gsl::not_null<sema::type*>>;
    // The enum's variant `name` as a constant
    // The variant an enum constant names, none for any other constant
    [[nodiscard]] auto variant_name(ip::index value) -> stdx::option<std::string_view>;
    [[nodiscard]] auto enum_constant(sema::type&      enum_type,
                                     std::string_view name,
                                     const source&    src) -> result<operand>;
    // `T.name`: an enum variant, or a member declaration
    [[nodiscard]] auto member_of(sema::type& owner, std::string_view name, const source& src)
        -> result<operand>;
    // A member the impl's target declares in its own body, which the impl's methods read bare
    [[nodiscard]] auto impl_target_member(impl_instance&   applied,
                                          std::string_view name,
                                          const source&    src) -> result<stdx::option<operand>>;

    // Field and element access (access.cc)
    [[nodiscard]] auto analyze_field_val(inst_id inst) -> result<operand>;
    // A read of the field `name` of what `object_ref` names
    [[nodiscard]] auto
    field_value(ref object_ref, std::string_view name, const source& src, bool checked = true)
        -> result<operand>;
    [[nodiscard]] auto analyze_field_ptr(inst_id inst) -> result<operand>;
    // The place of `object.name`, which `inst` names
    [[nodiscard]] auto
    field_ptr(inst_id inst, ref object_ref, std::string_view name, bool assigned, const source& src)
        -> result<operand>;

    // Tuples (tuples.cc)
    // The bounds a subscript range writes
    struct subscript_range {
        stdx::option<ref> lo;
        stdx::option<ref> hi;
        bool              inclusive;
    };
    // The object of a member access or subscript, an untyped `.{ a, b }` as the tuple it makes
    [[nodiscard]] auto resolve_object(ref object_ref, const source& src) -> result<operand>;
    // The tuple `object` is, directly or through a reference
    [[nodiscard]] auto indexed_tuple(const operand& object)
        -> stdx::option<const sema::types::struct_t&>;
    // A tuple's compile-time index, which names one of its elements
    [[nodiscard]] auto
    tuple_index(const sema::types::struct_t& tuple, ref at_ref, const source& src) -> result<usize>;
    // `t[a..b]`, the tuple of the elements its compile-time bounds select
    [[nodiscard]] auto tuple_slice(const sema::types::struct_t& tuple,
                                   ref                          object_ref,
                                   subscript_range              range,
                                   const source&                src) -> result<operand>;
    [[nodiscard]] auto analyze_elem_val(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_elem_ptr(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_ref_of(inst_id inst, bool is_pointer) -> result<operand>;
    [[nodiscard]] auto addressed_local(ref operand_ref, const source& src)
        -> stdx::option<local_address>;
    // `^x` of a known value inside a `const` initializer, which a local binding's address breaks
    [[nodiscard]] auto
    local_constant_address(ref operand_ref, ip::index known, sema::type& type, const source& src)
        -> result<stdx::option<operand>>;
    // `&x`, `&mut x`, `^x` or `^mut x` of the value `operand_ref` names
    [[nodiscard]] auto reference_to(ref operand_ref, u32 bits, bool is_pointer, const source& src)
        -> result<operand>;
    // Whether `&mut` of what `operand_ref` names may write through, for a lenient `ref_of`
    [[nodiscard]] auto writable_place(ref operand_ref, const operand& target, const source& src)
        -> result<bool>;
    // The implicit `&arg` of an argument passed for a read-only `&T`
    [[nodiscard]] auto
    borrow_argument(const sema::type& param, ref arg, const use_site& site, const source& src)
        -> result<stdx::option<operand>>;
    // Where a runtime read like `xs[i]` or `s.f` reads from, within globals too with `globals`
    [[nodiscard]] auto read_place(ref arg, const source& src, bool globals = false)
        -> result<stdx::option<place>>;
    // A `&type` to a copy of `value` that lives for the call
    [[nodiscard]] auto borrow_copy(const operand& value, sema::type& type, const source& src)
        -> result<operand>;
    // The argument `arg`, borrowed when `param` is a `&T` that `borrow_argument` takes it for
    [[nodiscard]] auto
    argument_for(const sema::type& param, ref arg, const use_site& site, const source& src)
        -> result<operand>;
    // The module-level declaration a `decl_val` names, when it has a GIR global
    [[nodiscard]] auto declared_global(ref r) const -> stdx::option<decl_id>;
    // The instance type in scope, or one enclosing it, whose member `decl` is
    [[nodiscard]] auto member_scope(decl_id decl) const -> stdx::option<nominal&>;
    // The impl applied in scope, or one enclosing the type in scope, whose member `decl` is
    [[nodiscard]] auto impl_scope(decl_id decl) const -> stdx::option<impl_instance&>;
    [[nodiscard]] auto analyze_deref(inst_id inst) -> result<operand>;
    // `*s[a..b]`, the array a range of known length spans
    [[nodiscard]] auto
    deref_slice(ref operand_ref, const operand& slice, bool as_place, const source& src)
        -> result<operand>;
    // The storage `r` names, spilling a value that has none into a slot
    [[nodiscard]] auto address_of(ref r, const source& src) -> result<place>;
    [[nodiscard]] auto spill(const gir::value& v, sema::type& type, bool to_entry) -> place;
    [[nodiscard]] auto load(const place& p) -> gir::value;
    // A place with its address computed, a tagged union's payload included
    [[nodiscard]] auto settle(const place& p) -> place;
    // Loads a place, checking a tagged union's active field first
    [[nodiscard]] auto read(const place& p, const source& src) -> result<gir::value>;
    // The storage of an operand whose instruction isn't at hand, spilling a value with none
    [[nodiscard]] auto operand_address(const operand& op, const source& src) -> result<place>;
    // A known aggregate's slot in a runtime body, built in its entry once for every read of it
    [[nodiscard]] auto entry_aggregate(const operand& op, const source& src)
        -> result<stdx::option<place>>;
    [[nodiscard]] auto global_place(std::string_view symbol, sema::type& type, bool is_mutable)
        -> place;
    // `type` as a binding named by `r` holds it, mutable unless the binding is immutable
    [[nodiscard]] auto binding_view(ref r, sema::type& type) -> sema::type&;
    // What a pointer or reference place points at, else the place itself
    [[nodiscard]] auto through_pointer(const place& base, const source& src, bool checked = true)
        -> result<place>;
    // The place a pointer or reference value points at
    [[nodiscard]] auto pointer_place(const operand& ptr, const source& src) -> result<place>;
    // What a pointer points at, read at compile time where it can be, as `*p` reads it
    [[nodiscard]] auto read_through_pointer(const operand& ptr, const source& src)
        -> result<operand>;
    [[nodiscard]] auto field_index(sema::type& type, std::string_view name, const source& src)
        -> result<usize>;
    // Whether a struct's field only exists at compile time, like a `comptime_int` or a `type`
    [[nodiscard]] static auto comptime_only_field(const sema::type& type, std::string_view name)
        -> bool;
    [[nodiscard]] auto field_place(const place& object, std::string_view name, const source& src)
        -> result<place>;

    // Bit-packed aggregates (packed.cc)
    // Rejects a field a bit-packed `kind` can't hold
    [[nodiscard]] auto check_packed_field(sema::type&      field,
                                          std::string_view name,
                                          std::string_view kind,
                                          const source&    src) -> result<void>;
    [[nodiscard]] auto reject_packed_alignment(std::string_view name,
                                               std::string_view kind,
                                               const source&    src) -> result<void>;
    [[nodiscard]] auto check_packed_width(u64 bits, std::string_view kind, const source& src)
        -> result<void>;
    // The integer a `packed T(iN)` declares, checked to be as wide as the `bits` its fields fill
    [[nodiscard]] auto declared_backing(gsl::span<const inst_id> body,
                                        u64                      bits,
                                        std::string_view         kind,
                                        const source& src) -> result<stdx::option<sema::type&>>;
    // The layout of field `index` of the bit-packed `type`
    [[nodiscard]] auto packed_layout(sema::type& type, usize index, sema::type& field)
        -> packed_bits;
    [[nodiscard]] static auto field_type_at(sema::type& type, usize index) -> sema::type&;
    // Field `index` of a bit-packed aggregate's place, which has no address of its own
    [[nodiscard]] auto packed_place(const place& base, usize index, sema::type& field) -> place;
    // Field `index` read out of a bit-packed aggregate value
    [[nodiscard]] auto
    packed_extract(const gir::value& object, sema::type& type, usize index, sema::type& field)
        -> gir::value;
    [[nodiscard]] auto packed_read(const place& p) -> gir::value;
    void               packed_store(const place& p, const gir::value& value);
    // The `fbits` bits at `offset` of `backing` as `field`
    [[nodiscard]] auto
    bits_extract(const gir::value& backing, const packed_bits& at, sema::type& field) -> gir::value;
    // `old` with the bits at `at` replaced by `value`, a `field`
    [[nodiscard]] auto bits_merge(const gir::value&  old,
                                  const packed_bits& at,
                                  sema::type&        field,
                                  const gir::value&  value) -> gir::value;
    [[nodiscard]] auto backing_int(u32 bits) -> sema::type&;
    // A union's active field as the variant of its tag enum it names
    [[nodiscard]] auto union_tag_as_enum(const operand& op,
                                         sema::type&    union_type,
                                         sema::type&    enum_type,
                                         const source&  src) -> result<operand>;
    // Stores a zero `bits`-wide backing integer to start a bit-packed initializer
    void zero_backing(const place& whole, u32 bits);
    // A known bit-packed value built field by field, each field's bits already known
    [[nodiscard]] auto materialize_packed(const ip::value& value,
                                          sema::type&      type,
                                          const source&    src) -> result<gir::value>;

    [[nodiscard]] auto index_operand(ref index_ref, const source& src) -> result<gir::value>;
    // Guards `index < bound` (`<=` past a sentinel) for a `usize` bound. Both sides compare as one
    // unsigned type wide enough for either, so a negative index wraps past every length and one
    // wider than `usize` isn't truncated first
    [[nodiscard]] auto
    bounds_check(const gir::value& index, const gir::value& bound, bool sentinel, const source& src)
        -> result<void>;
    // An element's place, `written` when a store follows, which orders a vector lane's load
    [[nodiscard]] auto
    elem_place(const place& object, ref index_ref, const source& src, bool written = false)
        -> result<place>;
    [[nodiscard]] auto comptime_field(ip::index object, std::string_view name, const source& src)
        -> result<operand>;
    // The name of field `index` of a struct or union
    [[nodiscard]] static auto field_name_at(const sema::type& type, usize index)
        -> std::string_view;
    // Reports `name` read from a value of `type`, which has no such field
    [[nodiscard]] auto no_field(sema::type& type, std::string_view name, const source& src)
        -> stdx::err<stop>;
    // Reports the address of an untyped `.{ ... }`
    [[nodiscard]] auto untyped_address(const source& src) -> stdx::err<stop>;
    // Reports `x.name()` where `owner`'s `name` takes no `self`
    [[nodiscard]] auto not_a_method(sema::type& owner, std::string_view name, const source& src)
        -> stdx::err<stop>;
    // The value of a pack at a compile-time index
    [[nodiscard]] auto pack_elem(pack_ref pack, ref at_ref, const source& src) -> result<operand>;
    // The name of the pack an `x[...]` source indexes, or "pack"
    [[nodiscard]] auto indexed_pack_name(const source& src) const -> std::string_view;
    // The pack of the elements a pack's compile-time slice bounds select
    [[nodiscard]] auto pack_slice(pack_ref          pack,
                                  stdx::option<ref> lo_ref,
                                  stdx::option<ref> hi_ref,
                                  bool              inclusive,
                                  const source&     src) -> result<operand>;
    [[nodiscard]] auto comptime_elem(ip::index object, ip::index at, const source& src)
        -> result<operand>;

    // Ranges, slicing and `for` (iteration.cc)
    [[nodiscard]] auto analyze_range(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_bind(inst_id inst) -> result<operand>;
    // A slice of a value known at compile time, holding the elements it covers
    [[nodiscard]] auto comptime_slice(ref               object_ref,
                                      stdx::option<ref> lo_ref,
                                      stdx::option<ref> hi_ref,
                                      bool              inclusive,
                                      const source&     src) -> result<operand>;
    [[nodiscard]] auto analyze_slice(inst_id inst) -> result<operand>;
    // Reports slicing a type that holds no elements to slice
    [[nodiscard]] auto unsliceable(sema::type& type, const source& src) -> result<operand>;
    [[nodiscard]] auto analyze_for(inst_id inst) -> result<operand>;
    [[nodiscard]] auto usize_bound(ref r, const source& src) -> result<gir::value>;
    // The type a `for` range counts in
    [[nodiscard]] auto counter_type(const range_operands& r) -> sema::type&;
    // Reports a `for` range bound that isn't an integer
    [[nodiscard]] auto check_range_bounds(const range_operands& r, const source& src)
        -> result<void>;
    // Every value a range takes, when both its bounds are known
    [[nodiscard]] auto known_range(const range_operands& r, bool inclusive)
        -> stdx::option<value_range>;
    // A `for` capture's type, a `&v` or `^v` one's checked against the iterable it reaches into
    [[nodiscard]] auto for_capture_type(const source&      src,
                                        usize              at,
                                        ast::type_modifier modifier,
                                        sema::type&        elem,
                                        bool               is_const,
                                        bool is_poly) -> result<gsl::not_null<sema::type*>>;
    // A `for` at compile time, binding each iteration's values as constants
    [[nodiscard]] auto run_for(inst_id                  inst,
                               gsl::span<const ref>     iterables,
                               const for_captures&      captures,
                               gsl::span<const inst_id> body,
                               gsl::span<const inst_id> else_body) -> result<operand>;

    // `match` (match.cc)
    // Reports a subject no pattern can be matched against
    [[nodiscard]] auto check_match_subject(const sema::type& type, const source& src)
        -> result<void>;
    [[nodiscard]] auto analyze_match(inst_id inst) -> result<operand>;
    // Resolves a value to match and checks it can be matched
    [[nodiscard]] auto match_subject_of(ref operand_ref, bool comptime_match, const source& src)
        -> result<match_subject>;
    // `match (.{ a, b })`, with each value a column of its own
    [[nodiscard]] auto analyze_subjects_match(inst_id                       inst,
                                              std::vector<match_subject>    subjects,
                                              const std::vector<match_arm>& arms,
                                              u32                           match_flags,
                                              stdx::option<u32> catch_all) -> result<operand>;
    // A multi-value arm's pattern, as one child per value it constrains
    [[nodiscard]] auto subjects_pattern(inst_id pat, gsl::span<const match_subject> subjects)
        -> result<sema::pattern::node_ptr>;
    // The names an alternative binds, checked to be bindable
    [[nodiscard]] auto arm_names(const sema::pattern::node& node) -> result<arm_signature>;
    // Reports an arm no path reaches and a value no arm covers
    [[nodiscard]] auto check_decision_tree(const sema::pattern::decision_tree&          tree,
                                           const std::vector<sema::pattern::row_input>& rows,
                                           gsl::span<const inst_id>      row_patterns,
                                           const std::vector<match_arm>& arms,
                                           stdx::option<u32>             catch_all,
                                           u32                           match_flags,
                                           const source&                 src) -> result<void>;
    // Warns when one place is listed twice and a `&mut` capture of it can change the other
    void               warn_aliased_subjects(gsl::span<const match_subject>               subjects,
                                             const std::vector<sema::pattern::row_input>& rows);
    [[nodiscard]] auto match_arms(inst_id inst) -> std::vector<match_arm>;
    [[nodiscard]] auto capture_name(const ast::capture_t& capture) const -> std::string_view;
    // A pattern's value as written, which must be known at compile time
    [[nodiscard]] auto pattern_operand(gsl::span<const inst_id> body, const source& src)
        -> result<operand>;
    // Replaces an `unroll |x|` arm with one arm per value of `type`, the copies after every arm
    [[nodiscard]] auto unroll_arm(std::vector<match_arm>&                            arms,
                                  std::vector<std::vector<sema::pattern::node_ptr>>& patterns,
                                  u32                                                arm,
                                  sema::type&                                        type,
                                  const source& src) -> result<void>;
    // A match on a type takes no guard or capture, and needs a catch-all arm
    [[nodiscard]] auto check_type_match(stdx::option<u32> catch_all, const source& src)
        -> result<void>;
    // A pattern's value, which must be known at compile time
    [[nodiscard]] auto pattern_value(gsl::span<const inst_id> body,
                                     sema::type&              type,
                                     const source&            src) -> result<ip::index>;
    // A nested pattern, unlike a whole one, must be known at compile time
    [[nodiscard]] auto
    pattern_node(inst_id pat, sema::type& type, bool place_is_const = false, bool top_level = true)
        -> result<sema::pattern::node_ptr>;
    // A pattern's value when it is known at compile time, none when it is only known at runtime
    [[nodiscard]] auto known_pattern(gsl::span<const inst_id> body,
                                     sema::type&              type,
                                     const source& src) -> result<stdx::option<ip::index>>;
    // A pattern compared whole at runtime, tested in source order
    [[nodiscard]] auto opaque_pattern(inst_id pat, sema::type& type, bool top_level)
        -> result<sema::pattern::node_ptr>;
    // `"ab"` against bytes: a slice's length and bytes, or an array's bytes
    [[nodiscard]] auto string_pattern(inst_id pat, ip::index text, sema::type& type)
        -> result<sema::pattern::node_ptr>;
    // Whether the known `value` passes an opaque pattern, known at compile time too
    [[nodiscard]] auto known_opaque(const sema::pattern::node& node,
                                    ip::index                  value,
                                    const source&              src) -> result<bool>;
    // Whether `subject` passes the opaque pattern `pat`
    [[nodiscard]] auto opaque_test(const gir::value& subject, inst_id pat) -> result<gir::value>;
    // The `|x|` a `pat_capture` was written as
    [[nodiscard]] auto pattern_capture(inst_id pat) const -> const ast::capture_t&;
    // `.{ ... }` against an array, a struct or a slice
    [[nodiscard]] auto aggregate_pattern(inst_id pat, sema::type& type, bool place_is_const)
        -> result<sema::pattern::node_ptr>;
    // `.name(p)` against a tagged union, the payload matched by `p`
    [[nodiscard]] auto variant_pattern(inst_id pat, sema::type& type, bool place_is_const)
        -> result<sema::pattern::node_ptr>;
    // The error for a compile-time match that reaches an undefined value
    [[nodiscard]] auto undefined_match(const source& src) -> stdx::err<stop>;
    // Whether the known `value` matches `node`, collecting the values its captures bind
    [[nodiscard]] auto known_match(const sema::pattern::node&                           node,
                                   ip::index                                            value,
                                   std::vector<std::pair<std::string_view, ip::index>>& bound,
                                   const source&                                        src,
                                   const stdx::option<comptime_alias>& at = stdx::none)
        -> result<bool>;
    // Binds each name an arm's patterns capture to what `lookup` gives for it
    template <typename Lookup> void bind_arm_names(const match_arm& arm, Lookup&& lookup);
    // The value of a runtime match that runs entirely at compile time to a number or `bool`
    [[nodiscard]] auto fold_match(const std::vector<match_arm>&                arms,
                                  const std::vector<sema::pattern::row_input>& rows,
                                  gsl::span<const ref>                         operand_refs,
                                  const source& src) -> result<stdx::option<operand>>;
    // A compile-time `match` on a type or untyped number, comparing each pattern's value
    [[nodiscard]] auto match_by_value(const std::vector<match_arm>& arms,
                                      stdx::option<u32>             catch_all,
                                      const operand&                scrutinee,
                                      sema::type&                   type,
                                      const source&                 src) -> result<operand>;
    // A `match` at compile time, which analyzes only the arm it takes
    [[nodiscard]] auto run_match(const std::vector<match_arm>&                 arms,
                                 const std::vector<sema::pattern::row_input>&  rows,
                                 gsl::span<const operand>                      scrutinees,
                                 const source&                                 src,
                                 bool                                          binding,
                                 gsl::span<const stdx::option<comptime_alias>> roots)
        -> result<operand>;
    // The arms a subject known at compile time can't reach
    [[nodiscard]] auto arms_ruled_out(usize                                        count,
                                      const std::vector<sema::pattern::row_input>& rows,
                                      const operand& scrutinee) -> std::vector<bool>;
    [[nodiscard]] auto emit_match(const std::vector<match_arm>&                arms,
                                  const std::vector<sema::pattern::row_input>& rows,
                                  const sema::pattern::decision_tree&          tree,
                                  gsl::span<const match_subject>               subjects,
                                  const source&                                src,
                                  stdx::option<u32>                            binding_else,
                                  bool destructures) -> result<operand>;
    [[nodiscard]] auto scrutinee_address(ref            operand_ref,
                                         const operand& scrutinee,
                                         sema::type&    type,
                                         bool           aggregate,
                                         bool           aliased,
                                         const source&  src) -> result<match_root>;
    // A capture's slot type, a `&v` or `^v` capture's checked against where it's reached
    [[nodiscard]] auto capture_type(const sema::pattern::capture_site& site, capture_access root)
        -> result<gsl::not_null<sema::type*>>;
    // Where a compile-time `match` takes its scrutinee apart, when a capture aliases it
    [[nodiscard]] auto
    comptime_scrutinee(ref operand_ref, const operand& scrutinee, const source& src)
        -> result<stdx::option<comptime_alias>>;
    // Whether `r` names a `mut?` parameter, whose argument has its caller's mutability
    [[nodiscard]] auto names_poly_param(ref r, const source& src) -> result<bool>;
    // A capture's type under its modifier, `what` naming the value in its errors
    [[nodiscard]] auto alias_type(ast::type_modifier modifier,
                                  sema::type&        value_type,
                                  capture_access     access,
                                  std::string_view   what,
                                  const source&      src) -> result<gsl::not_null<sema::type*>>;
    [[nodiscard]] auto occurrence_address(const match_lowering& m, usize occ) -> result<gir::value>;
    [[nodiscard]] auto emit_decision(const match_lowering& m, usize node) -> result<void>;
    [[nodiscard]] auto slot_operand(const capture_slot& slot) -> operand;
    // Binds the names an arm's patterns capture to the arm's slots
    void bind_slots(const match_lowering& m, usize arm, bool read_only = false);

    // Types with no declaration (synthesized.cc)
    [[nodiscard]] auto analyze_merge_enums(inst_id inst) -> result<operand>;
    // `@Enum(desc)`, one enum per call site and descriptor
    [[nodiscard]] auto builtin_enum(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@Struct(desc)` and `@Union(desc)`, one type per call site and descriptor
    [[nodiscard]] auto builtin_struct(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_union(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The tuple a `@Struct` descriptor with `is_tuple` names
    [[nodiscard]] auto built_tuple(gsl::span<const synthetic_field> fields,
                                   bool                             is_extern,
                                   bool                             is_packed,
                                   const source&                    src) -> result<operand>;
    // The anonymous struct a `@Struct` descriptor with `is_anonymous` names
    [[nodiscard]] auto built_anonymous(gsl::span<const synthetic_field> fields,
                                       bool                             has_layout,
                                       const source&                    src) -> result<operand>;
    // `@Tuple(types)`, the tuple of the listed element types
    [[nodiscard]] auto builtin_tuple(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The fields a `StructInfo` or `UnionInfo` lists
    [[nodiscard]] auto descriptor_fields(ip::index        desc,
                                         std::string_view builtin_name,
                                         bool             is_struct,
                                         const source& src) -> result<std::vector<synthetic_field>>;
    // A field of a compile-time aggregate, none when it isn't known
    [[nodiscard]] auto known_field(ip::index object, std::string_view name, const source& src)
        -> result<stdx::option<ip::index>>;
    // An enum value as the enum merged from it, its tag rewritten where the merge moved it
    [[nodiscard]] auto widen_enum(const operand& op, sema::type& target, const source& src)
        -> result<operand>;
    // Whether `type` is `builtin.AnyError`, which every error enum converts to implicitly
    [[nodiscard]] auto is_any_error(const sema::type& type) -> bool;
    // An enum value as an `AnyError`, built by `builtin.__ghoti_any_error`
    [[nodiscard]] auto to_any_error(const operand& op, const source& src) -> result<operand>;

    // `a ++ b` of two compile-time arrays or slices (concat.cc)
    [[nodiscard]] auto analyze_concat(inst_id inst) -> result<operand>;

    // Unwrapping (unwrap.cc)
    [[nodiscard]] auto analyze_unwrap(inst_id inst) -> result<operand>;
    // Unwraps `op`, the value of `inst`'s operand
    [[nodiscard]] auto unwrap_value(inst_id inst, const operand& op) -> result<operand>;
    // `if (x) |v| a else |e| b`
    [[nodiscard]] auto analyze_unwrap_branch(inst_id inst) -> result<operand>;
    // The shape an `if` or `while` capture unwraps, its `else` capture checked
    [[nodiscard]] auto capture_shape(const operand&                      op,
                                     const stdx::option<ast::capture_t>& residual,
                                     std::string_view                    construct,
                                     const source&                       cond_src,
                                     const source& src) -> result<unwrap_shape>;
    // Binds an unwrapping capture's `bind` in `body` to `value`
    auto bind_unwrapped(gsl::span<const inst_id> body, u32 slot, const operand& value) -> void;
    // A `|v|` payload capture's slot, a copy or the address the `Flow` holds
    [[nodiscard]] auto payload_capture(const ast::capture_t& capture,
                                       const flow_result&    flow,
                                       const unwrap_shape&   shape) -> result<operand>;
    // A payload capture of a compile-time `Flow`, the payload or its address
    [[nodiscard]] auto known_capture(const ast::capture_t& capture,
                                     const flow_result&    flow,
                                     sema::type&           cap_type) -> result<operand>;
    [[nodiscard]] auto residual_capture(const flow_result& flow, const unwrap_shape& shape)
        -> operand;
    [[nodiscard]] auto analyze_residual(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_ret_residual(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_residual_item(inst_id inst) -> result<operand>;
    // A `return` with errdefers pending asks its value's `branch` whether it fails
    [[nodiscard]] auto analyze_ret_failure(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_failure_is_set(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_failure_residual(inst_id inst) -> result<operand>;
    // The impl of the `builtin` interface `name` for `target`, none when it has none
    [[nodiscard]] auto prelude_impl(sema::type& target, std::string_view name, const source& src)
        -> result<stdx::option<impl_instance&>>;
    [[nodiscard]] auto associated_type(impl_instance&   applied,
                                       std::string_view name,
                                       const source&    src) -> result<stdx::option<sema::type&>>;
    [[nodiscard]] auto call_impl_method(impl_instance&       applied,
                                        std::string_view     name,
                                        std::vector<operand> args,
                                        const source&        src) -> result<operand>;
    [[nodiscard]] auto unwrap_shape_of(sema::type& operand_type, const source& src)
        -> result<stdx::option<unwrap_shape>>;
    // Calls `branch` on the operand's address and tests the `Flow` it returns
    [[nodiscard]] auto
    emit_flow(ref operand_ref, const operand& op, const unwrap_shape& shape, const source& src)
        -> result<flow_result>;
    // Reads the `continue` payload through the reference the `Flow` holds
    [[nodiscard]] auto flow_output(const flow_result& flow, const unwrap_shape& shape)
        -> gir::value;
    [[nodiscard]] auto propagation_for(const operand&      op,
                                       const unwrap_shape& shape,
                                       const source&       src) -> result<propagation>;

    // Initializers (init.cc)
    [[nodiscard]] auto analyze_init_struct(inst_id inst) -> result<operand>;
    // `base with .{ ... }`: a copy of the struct `base` with the listed fields replaced
    [[nodiscard]] auto analyze_with_init(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_init_array(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_array_lit(inst_id inst) -> result<operand>;
    // The initializer `inst` builds as a `type`
    [[nodiscard]] auto init_as(inst_id inst, sema::type& type, const source& src)
        -> result<operand>;
    [[nodiscard]] auto init_struct(inst_id inst, sema::type& type, const source& src)
        -> result<operand>;
    // A tuple from the values a positional `.{ a, b }` or `T{ a, b }` lists
    [[nodiscard]] auto init_tuple(inst_id inst, sema::type& type, const source& src)
        -> result<operand>;
    // The values a positional initializer lists, none for one that names fields
    [[nodiscard]] auto positional_values(inst_id inst) -> stdx::option<gsl::span<const ref>>;
    // The values a positional initializer lists, each `x...` entry as the values it spreads
    [[nodiscard]] auto positional_operands(inst_id inst, const source& src)
        -> result<std::vector<operand>>;
    // The values `x...` spreads: a pack's, or a tuple's elements
    [[nodiscard]] auto spread_values(ref spread_ref, const source& src)
        -> result<std::vector<operand>>;
    // A pack named as a value, the tuple of its values
    [[nodiscard]] auto pack_tuple(pack_ref pack, const source& src) -> result<operand>;
    // The type of the tuple a pack named as a value is
    [[nodiscard]] auto pack_tuple_type(pack_ref pack, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // A tuple or anonymous struct of `values`, each converted to its field's type
    [[nodiscard]] auto build_fields(sema::type&              type,
                                    gsl::span<const operand> values,
                                    const source&            src) -> result<operand>;
    // The values an untyped `.{ ... }` lists, each typed as a pack argument is, and their names
    struct literal_parts {
        std::vector<std::string_view> names; // empty for a positional literal
        std::vector<operand>          values;
    };
    [[nodiscard]] auto literal_parts_of(inst_id inst, const source& src) -> result<literal_parts>;
    // The type an untyped `.{ ... }` has: a tuple, or an anonymous struct when it names its fields
    [[nodiscard]] auto literal_type(inst_id inst, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    [[nodiscard]] auto literal_type(const literal_parts& parts, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // An untyped `.{ ... }` as the value of that type
    [[nodiscard]] auto aggregate_literal(inst_id inst, const source& src) -> result<operand>;
    // Whether `op` is an untyped `.{ ... }`, which has a type of its own where nothing gives it one
    [[nodiscard]] auto is_aggregate_literal(const operand& op) -> bool {
        const auto init{op.as_opt<anon_init>()};
        return init && mod().tag_of(init->inst) != tag::range;
    }
    [[nodiscard]] auto init_union(inst_id inst, sema::type& type, const source& src)
        -> result<operand>;
    // A union whose `index` field holds `given`
    [[nodiscard]] auto
    union_of(sema::type& type, usize index, const operand& given, const source& src)
        -> result<operand>;
    [[nodiscard]] auto init_array(inst_id inst, sema::type& type, const source& src)
        -> result<operand>;
    // Each field's default, none for a field without one
    [[nodiscard]] auto field_defaults(sema::type& type) -> result<std::vector<default_source>>;
    [[nodiscard]] auto
    field_default(sema::type& type, usize index, const default_source& from, const source& src)
        -> result<operand>;
    [[nodiscard]] auto evaluate_field_default(sema::type&           type,
                                              usize                 index,
                                              const default_source& from,
                                              const source&         src) -> result<operand>;
    // Builds a folded aggregate constant into runtime storage
    [[nodiscard]] auto materialize(ip::index index, const source& src) -> result<gir::value>;
    // An element of a folded aggregate as the value its `slot` holds
    [[nodiscard]] auto materialized_element(ip::index element, sema::type& slot, const source& src)
        -> result<gir::value>;
    [[nodiscard]] auto materialize_slice(const ip::aggregate_value& agg,
                                         sema::type&                type,
                                         const source&              src) -> result<gir::value>;

    // Runtime safety (safety.cc)
    [[nodiscard]] auto usize_constant(u64 value) -> gir::value;
    // Reads each field's `excludes` from a `@Struct` descriptor into `fields`
    [[nodiscard]] auto descriptor_excludes(ip::index                     desc,
                                           std::vector<synthetic_field>& fields,
                                           bool                          plain_layout,
                                           const source&                 src) -> result<void>;
    // The values `valid` leaves out of a field of `type`
    [[nodiscard]] auto excluded_of(const sema::valid_range& valid, const sema::type& type) const
        -> sema::excluded_values;
    // A field's `excludes` as `@typeInfo` shows it
    [[nodiscard]] auto info_excludes(stdx::option<sema::valid_range> valid,
                                     sema::type&                     type,
                                     const source&                   src) -> result<ip::index>;
    // Refuses a value the field's `@[excludes(...)]` names: an error when it folds, else a panic
    [[nodiscard]] auto check_excluded(const ranged_field& field,
                                      const operand&      value,
                                      sema::type&         type,
                                      const source&       src) -> result<void>;
    // `value`, about to be stored in field `index` of the struct `type`, checked as above
    [[nodiscard]] auto
    checked_field(sema::type& type, usize index, const operand& value, const source& src)
        -> result<operand>;
    // The active variant's index of the tagged union at `address`, as an `i32`
    [[nodiscard]] auto active_variant(const gir::value& address) -> gir::value;
    // Whether `variant` is the active one of the tagged union at `address`
    [[nodiscard]] auto is_active_variant(const gir::value& address, u64 variant) -> gir::value;
    // Where `variant`'s payload, a `payload_type`, lies in the tagged union at `address`
    [[nodiscard]] auto
    union_payload(const gir::value& address, u64 variant, sema::type& payload_type) -> gir::value;
    [[nodiscard]] auto string_slice(std::string_view text, sema::type& slice_type) -> gir::value;
    // A string constant viewed as a slice of `slice_type`, copied when the slice is mutable
    [[nodiscard]] auto string_as_slice(std::string_view text, sema::type& slice_type) -> gir::value;
    [[nodiscard]] auto emit_panic(std::string_view message, const source& src) -> result<void>;
    [[nodiscard]] auto emit_panic(gir::value message, source_location at, const source& src)
        -> result<void>;
    // Calls the weak handler `name` with a message and the location it reports
    [[nodiscard]] auto
    call_handler(std::string_view name, gir::value message, source_location at, const source& src)
        -> result<void>;
    // Continues where `ok` holds, panicking with `message` where it doesn't
    [[nodiscard]] auto guard(gir::value ok, std::string_view message, const source& src)
        -> result<void>;
    [[nodiscard]] auto check_not_null(const gir::value& ptr, const source& src) -> result<void>;
    [[nodiscard]] auto check_active_field(const gir::value& union_address,
                                          u64               field,
                                          std::string_view  name,
                                          const source&     src) -> result<void>;

    // Operators (arith.cc)
    // A reference's referent, read at compile time or at runtime, and any other operand as is
    [[nodiscard]] auto read_reference(const operand& op, const source& src) -> result<operand>;
    [[nodiscard]] auto analyze_binary(inst_id inst, tag t) -> result<operand>;
    // The binary operator later in `body` whose left side is `call`, read through its reference
    [[nodiscard]] auto reading_binary(gsl::span<const inst_id> body, inst_id call) const
        -> stdx::option<inst_id>;
    [[nodiscard]] auto analyze_unary(inst_id inst, tag t) -> result<operand>;
    // `++`/`--`'s value, which must be an integer
    [[nodiscard]] auto analyze_int_only(inst_id inst) -> result<operand>;
    // A unary operator of an inferred cast, once the type it is used as is known
    [[nodiscard]] auto unary_as(inst_id inst, sema::type& target, const source& src)
        -> result<operand>;
    [[nodiscard]] auto unary_of(inst_id inst, tag t, const operand& operand_value)
        -> result<operand>;
    [[nodiscard]] auto analyze_bool_op(inst_id inst, bool is_and) -> result<operand>;
    [[nodiscard]] auto
    analyze_shift(inst_id inst, const binary_info& info, const operand& lhs, const operand& rhs)
        -> result<operand>;
    [[nodiscard]] auto
    fold_shift(const binary_info& info, const operand& lhs, const operand& rhs, const source& src)
        -> result<operand>;
    // `u == .field` on a tagged union, none for any other comparison
    [[nodiscard]] auto
    compare_tag(const binary_info& info, const operand& lhs, const operand& rhs, const source& src)
        -> result<stdx::option<operand>>;
    // A comparison of pointers or `nullptr`, none for any other comparison
    [[nodiscard]] auto compare_pointers(const binary_info& info,
                                        const operand&     lhs,
                                        const operand&     rhs,
                                        const source&      src) -> result<stdx::option<operand>>;
    // `lhs op rhs` when both are known and the operation doesn't fault, else none
    // `r` computed again in the wider `target`, when it has an untyped side
    [[nodiscard]] auto widened_arithmetic(ref r, sema::type& target, const source& src)
        -> result<stdx::option<gir::value>>;
    [[nodiscard]] auto fold_into_merge(const binary_info& info,
                                       const operand&     lhs,
                                       const operand&     rhs,
                                       const source&      src) -> result<stdx::option<operand>>;
    [[nodiscard]] auto fold_binary(const binary_info& info,
                                   sema::type&        peer,
                                   const operand&     lhs,
                                   const operand&     rhs,
                                   const source&      src) -> result<stdx::option<operand>>;
    [[nodiscard]] auto fold_float(const binary_info& info, sema::type& peer, f128 lhs, f128 rhs)
        -> stdx::option<operand>;
    [[nodiscard]] auto domain_of(const sema::type& t) const -> gir::semantics::int_domain;
    // Whether `gir::semantics` folds `t`'s values, which it does up to 128 bits
    [[nodiscard]] auto folds_exactly(const sema::type& t) const -> bool;
    // Whether the runtime instruction for `op` on `t` checks for overflow
    [[nodiscard]] auto checks_overflow(gir::semantics::int_op op, const sema::type& t) const
        -> bool;

    // Coercion (coerce.cc)
    [[nodiscard]] auto coerce(const operand& op, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // Reports a runtime number converted to a compile-time one, which only a known value becomes
    [[nodiscard]] auto reject_runtime_to_comptime(const operand& op,
                                                  sema::type&    target,
                                                  const source&  src) -> result<void>;
    // What a mismatch with a `target` that wraps success values adds: the type it wraps
    [[nodiscard]] auto wrap_hint(const sema::type& from, sema::type& target, const source& src)
        -> result<std::string>;
    // Whether every value meeting at `m` is a `target` or one `target`'s success wrapping takes
    [[nodiscard]] auto merge_wraps(merge_ref m, sema::type& target, const source& src)
        -> result<bool>;
    // `op` as a wrapping `target` (like returning `i32` as `Option(i32)`); none if not
    [[nodiscard]] auto
    wrap_success(const operand& op, sema::type& target, const source& src, const use_site& site)
        -> result<stdx::option<operand>>;
    // `coerce`, reporting a missing conversion in the words of `site`
    [[nodiscard]] auto
    coerce_to(const operand& op, sema::type& target, const source& src, const use_site& site)
        -> result<operand>;
    // `what` names a builtin the operands are given to, which the error then names
    [[nodiscard]] auto peer_type(gsl::span<const operand>       ops,
                                 const source&                  src,
                                 stdx::option<std::string_view> what = stdx::none)
        -> result<gsl::not_null<sema::type*>>;
    // Whether `op` is text known at compile time, which converts to a slice as an array doesn't
    [[nodiscard]] auto is_known_text(const operand& op) const -> bool;
    // `op`, an array of type `from`, as the slice `target` of its elements, none when they disagree
    [[nodiscard]] auto
    array_to_slice(const operand& op, sema::type& from, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // Views `from` array at `address` as element slice; `[]mut` requires `writable` storage
    [[nodiscard]] auto
    array_as_slice(const gir::value& address, sema::type& from, sema::type& target, bool writable)
        -> result<stdx::option<operand>>;
    // The bytes a known `u8` aggregate holds, none when one isn't known
    [[nodiscard]] auto known_bytes(const ip::aggregate_value& agg, sema::type& elem)
        -> stdx::option<std::string>;
    // A known array as a compile-time slice of the same elements, none when the types disagree
    [[nodiscard]] auto comptime_slice_of(ip::index array, sema::type& from, sema::type& target)
        -> stdx::option<operand>;
    // The slice viewing all of the array at `address`
    [[nodiscard]] auto slice_of_array(const gir::value& address, sema::type& from)
        -> result<gir::value>;
    // A `slice_type` value of `len` elements from `ptr`
    [[nodiscard]] auto assemble_slice(const gir::value& ptr,
                                      const gir::value& len,
                                      sema::type&       slice_type) -> gir::value;
    // The runtime address of a part of a global, or a slice of elements from there
    [[nodiscard]] auto global_part(const ip::address_value& address, sema::type& type)
        -> gir::value;
    [[nodiscard]] auto as_runtime(const operand& op, const source& src) -> result<gir::value>;
    // The runtime address of a compile-time address that names no global
    [[nodiscard]] auto stored_pointee(const ip::address_value& address, sema::type& type)
        -> gir::value;
    // A function as a compile-time value of the function type `target`, none when it isn't one
    [[nodiscard]] auto comptime_callable(const operand& op, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A function or callable value as the erased `target`, none when it isn't one
    [[nodiscard]] auto as_erased_callable(const operand& op, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // A generic's instance for the parameters of `signature`
    [[nodiscard]] auto
    instance_for_signature(generic_fn& g, const sema::types::function& signature, const source& src)
        -> result<gsl::not_null<instance*>>;
    [[nodiscard]] auto materialize_merge(merge_ref m, sema::type& type, const source& src)
        -> result<gir::value>;
    // A `.{...}` or `.name` that takes its type from where it is used
    // The variant an enum literal names
    [[nodiscard]] auto literal_name(const enum_literal& literal) const -> std::string;
    // An enum literal as a compile-time value of `@EnumLiteral()`
    [[nodiscard]] auto literal_value(const enum_literal& literal) -> ip::index;
    // Whether a merge waiting for its type holds untyped literals, not untyped numbers
    [[nodiscard]] auto merge_holds_literals(merge_ref m) const -> bool;
    // Whether every arm of a merge waiting for its type is an untyped number or an inferred cast
    [[nodiscard]] auto        merge_is_numeric(merge_ref m) -> bool;
    [[nodiscard]] static auto is_untyped_literal(const operand& op) -> bool {
        return op.is<anon_init>() || op.is<enum_literal>() || op.is<cast_ref>() ||
               op.is<implicit_call>() || op.is<implicit_unwrap>() || op.is<slice_literal>();
    }
    // An untyped literal, or a merge of untyped literal arms, still waiting for a type
    [[nodiscard]] auto awaits_type(const operand& op) const -> bool {
        if (const auto m{op.as_opt<merge_ref>()}) { return merge_holds_literals(*m); }
        return is_untyped_literal(op);
    }
    // Whether an untyped value, or every arm of a merge of them, can take the type of `target`
    [[nodiscard]] auto untyped_takes(const operand& op, const sema::type& target) const -> bool;
    [[nodiscard]] auto slice_literal_as(slice_literal lit, sema::type& target, const source& src)
        -> result<operand>;
    [[nodiscard]] auto concrete(const operand& op, const source& src) -> result<operand>;

    // Locals and memory (memory.cc)
    [[nodiscard]] auto analyze_alloc_mut(inst_id inst, bool is_comptime_alloc) -> result<operand>;
    // Leaves a `let mut` its failed first store never typed holding no value, as a failed one does
    auto forget_untyped_target(inst_id failed) -> void;
    // Reports an untyped `undefined` bound at runtime, which has nothing to be
    [[nodiscard]] auto reject_untyped_undefined(const operand& value, const source& src)
        -> result<void>;
    [[nodiscard]] auto store_comptime(const comptime_place& p,
                                      const operand&        value,
                                      const source&         src) -> result<void>;
    [[nodiscard]] auto load_comptime(const comptime_place& p) -> operand;
    // Element `step` of compile-time memory's whole value, undefined where nothing set it
    [[nodiscard]] auto contents_element(stdx::option<ip::index> whole,
                                        sema::type&             container,
                                        const comptime_step&    step) -> ip::index;
    // Stores `value` at `path` in compile-time memory, touching only what the path reaches
    [[nodiscard]] auto store_contents(comptime_contents&             node,
                                      sema::type&                    type,
                                      gsl::span<const comptime_step> path,
                                      ip::index                      value,
                                      const source&                  src) -> result<void>;
    // Compile-time memory's whole value, built from its stored parts and kept whole after
    [[nodiscard]] auto materialize(comptime_contents& node, sema::type& type) -> ip::index;
    // The writable run of compile-time memory a range copy or `@memset` fills
    [[nodiscard]] auto comptime_range(const operand& dest, std::string_view what, const source& src)
        -> result<memory_view>;
    // `a[i..j] = v`, `@memcpy` and `@memmove` into compile-time memory
    [[nodiscard]] auto comptime_range_copy(const operand&   dest,
                                           const operand&   from,
                                           std::string_view what,
                                           const source&    src) -> result<void>;
    [[nodiscard]] auto comptime_fill(const operand& dest, const operand& value, const source& src)
        -> result<void>;
    // A runtime slot holding a copy of what comptime memory holds
    [[nodiscard]] auto comptime_copy(const comptime_place& p, const source& src) -> result<place>;
    // The compile-time address of a place in comptime memory as a value of `type`
    [[nodiscard]] auto memory_address(const comptime_place& p, sema::type& type) -> ip::index;
    // The place a compile-time address names
    [[nodiscard]] auto memory_place(const operand& op, const source& src)
        -> result<stdx::option<comptime_place>>;
    // The place an address names whatever type it was cast to, none once the memory has ended
    [[nodiscard]] auto named_place(const ip::memory_value& memory) -> stdx::option<comptime_place>;
    // A compile-time address cast to `target`, usable only where that is the memory's own type
    [[nodiscard]] auto recast_memory(ip::memory_value memory, sema::type& target, const source& src)
        -> result<ip::index>;
    // An untyped heap block made an array of what `target` points at, by its first cast
    [[nodiscard]] auto type_heap_block(const ip::memory_value& memory,
                                       comptime_alloc&         block,
                                       sema::type&             target,
                                       const source&           src) -> result<ip::index>;
    // Reports a use of a freed or untyped heap block
    [[nodiscard]] auto check_heap_use(const comptime_alloc& block, const source& src)
        -> result<void>;
    // What freezing made of each value it has met, by index
    using frozen_values = ankerl::unordered_dense::map<u32, ip::index>;
    // `value` with each address into a heap block made an address of the global the block becomes
    [[nodiscard]] auto freeze_heap(ip::index value, const source& src) -> result<ip::index>;
    [[nodiscard]] auto freeze_value(ip::index value, frozen_values& done, const source& src)
        -> result<ip::index>;
    [[nodiscard]] auto frozen_address(const ip::memory_value& memory,
                                      sema::type&             type,
                                      frozen_values&          done,
                                      const source&           src) -> result<ip::index>;
    // Reports a store compile-time code may not make to `p`'s memory
    [[nodiscard]] auto check_store(const comptime_place& p, const source& src) -> result<void>;
    // What a path reaches from compile-time contents holding a `type`
    [[nodiscard]] auto read_node(comptime_contents&             root,
                                 sema::type&                    type,
                                 gsl::span<const comptime_step> path) -> ip::index;
    // The place of a view's `i`th element
    [[nodiscard]] auto view_element(const memory_view& view, u64 i) const -> comptime_place;
    [[nodiscard]] auto byte_size(const sema::type& type) const -> u64;
    // Whether a heap block is addressed by bytes, with a value at each offset written
    [[nodiscard]] auto is_byte_block(u32 alloc) -> bool;
    // An untyped heap block used as bytes, by pointer arithmetic or `@sliceFromPtr`
    auto as_byte_block(const ip::memory_value& memory) -> void;
    // The view a slice or element pointer into a byte-addressed block reaches
    [[nodiscard]] auto byte_view(const ip::memory_value& memory, sema::type& held)
        -> stdx::option<memory_view>;
    // `byte_view` of a held address, none for any other operand
    [[nodiscard]] auto byte_view_of(const operand& held) -> stdx::option<memory_view>;
    [[nodiscard]] auto load_bytes(const comptime_place& p) -> operand;
    [[nodiscard]] auto store_bytes(const comptime_place& p, ip::index value, const source& src)
        -> result<void>;
    // A `type` read from a byte-addressed block's bytes, whatever values hold them
    [[nodiscard]] auto gather_bytes(u32 alloc, u64 byte, sema::type& type, const source& src)
        -> result<ip::index>;
    // Writes a cell, splitting the bits of any it partly covers into bytes
    [[nodiscard]] auto
    put_cell(u32 alloc, u64 byte, sema::type& type, comptime_contents contents, const source& src)
        -> result<void>;
    // Copies the values one byte-addressed range holds into another, false if it isn't one
    [[nodiscard]] auto
    copy_cells(const memory_view& into, const memory_view& from, const source& src) -> result<bool>;
    // A compile-time pointer moved by `by` elements, none unless it points into compile-time memory
    [[nodiscard]] auto step_memory(ip::index ptr, const big_int& by, const source& src)
        -> result<stdx::option<ip::index>>;
    // The number standing for a heap address at compile time, by block and offset
    [[nodiscard]] auto heap_address(const ip::memory_value& memory) -> stdx::option<u64>;
    // Reports a dereference of a pointer past the end of its memory
    [[nodiscard]] auto check_in_bounds(const comptime_place& p, const source& src) -> result<void>;
    // The global a byte-addressed block becomes: its values in place, the bytes between as `[k]u8`
    [[nodiscard]] auto frozen_bytes(u32 alloc, frozen_values& done, const source& src)
        -> result<std::string>;
    // An address into a frozen byte-addressed block, as a path through its global's fields
    [[nodiscard]] auto frozen_byte_address(const ip::memory_value& memory,
                                           sema::type&             type,
                                           const std::string&      symbol,
                                           const source&           src) -> result<ip::index>;
    // What a known address points at, an array it points at whole read as `want` element by element
    [[nodiscard]] auto address_elements(const ip::address_value& address, const sema::type& want)
        -> std::vector<ip::index>;
    // A known address cast to `target`, what it points at read as the new pointee where it can be
    [[nodiscard]] auto recast_address(ip::address_value address,
                                      sema::type&       target,
                                      const source&     src) -> result<ip::address_value>;
    // A `want` read through a known address, from the bits of the values there when they differ
    [[nodiscard]] auto read_address(const ip::address_value& address,
                                    sema::type&              want,
                                    const source& src) -> result<stdx::option<ip::index>>;
    // `^g[i]` of a module constant array names the global's element, so it can move through it
    [[nodiscard]] auto global_element_address(ref           operand_ref,
                                              sema::type&   address_type,
                                              const source& src) -> result<stdx::option<ip::index>>;
    // A known address moved by `by` elements, none unless it can move at compile time
    [[nodiscard]] auto step_address(ip::index ptr, const big_int& by, const source& src)
        -> result<stdx::option<ip::index>>;
    // The read-only global a heap block becomes, made the first time it is frozen
    [[nodiscard]] auto frozen_block(u32 alloc, frozen_values& done, const source& src)
        -> result<std::string>;
    // The memory an object's compile-time address names, held directly or in comptime memory
    [[nodiscard]] auto memory_target(const operand& object, const source& src)
        -> result<stdx::option<comptime_place>>;
    // The address an object holds, read from comptime memory when it is kept there
    [[nodiscard]] auto held_address(const operand& object) -> operand;
    // The elements an array in comptime memory, or a compile-time slice of one, views
    [[nodiscard]] auto view_of(const operand& object, const source& src)
        -> result<stdx::option<memory_view>>;
    // A compile-time slice of a view's elements from `lo` up to `hi`
    [[nodiscard]] auto memory_slice(const memory_view& view, u64 lo, u64 hi) -> ip::index;
    // The `len` elements from where a compile-time pointer points
    [[nodiscard]] auto slice_from(ip::index ptr, u64 len, sema::type& slice_type, const source& src)
        -> result<ip::index>;
    // A compile-time slice with its length set to `len`
    [[nodiscard]] auto with_length(ip::index slice, ip::index len, const source& src)
        -> result<ip::index>;
    // The elements from where a compile-time element pointer points to the end of its array
    [[nodiscard]] auto pointed_view(const operand& held, const source& src)
        -> result<stdx::option<memory_view>>;
    // The element a compile-time slice or element pointer reaches at an index
    [[nodiscard]] auto memory_element(const operand& object, ref index_ref, const source& src)
        -> result<stdx::option<comptime_place>>;
    // What a known pointer or slice holds
    [[nodiscard]] auto comptime_deref(const operand& ptr, const source& src)
        -> result<stdx::option<operand>>;
    // `.ptr` or `.len` of comptime memory or a compile-time slice
    [[nodiscard]] auto memory_field(const operand& object, std::string_view name, const source& src)
        -> result<stdx::option<operand>>;
    // Where a store to a comptime place or reference writes, through any reference it holds
    [[nodiscard]] auto comptime_destination(const operand& target, const source& src)
        -> result<stdx::option<comptime_place>>;
    // `current` with the element `path` leads to replaced by `value`
    [[nodiscard]] auto with_element(stdx::option<ip::index>        current,
                                    sema::type&                    type,
                                    gsl::span<const comptime_step> path,
                                    ip::index                      value,
                                    const source&                  src) -> result<ip::index>;
    // An element through a pointer into compile-time memory
    [[nodiscard]] auto pointee_elem_place(const comptime_place& p, ref index_ref, const source& src)
        -> result<operand>;
    // An element or field of comptime memory
    [[nodiscard]] auto comptime_elem_place(const comptime_place& p,
                                           ref                   index_ref,
                                           const source&         src) -> result<operand>;
    [[nodiscard]] auto comptime_field_place(const comptime_place& p,
                                            std::string_view      name,
                                            const source&         src) -> result<operand>;
    // Where a read like `xs[i]` or `s.f` of an array or struct in comptime memory reads from
    [[nodiscard]] auto comptime_read_place(ref r, const source& src)
        -> result<stdx::option<comptime_place>>;
    [[nodiscard]] auto analyze_let_value(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_const_local(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_store(inst_id inst) -> result<operand>;
    // What a store writes, which for `@field(x, name)` is the field its name picks
    [[nodiscard]] auto store_target(ref lhs_ref, const source& src) -> result<operand>;
    // Where a store to `target` writes: a place, a written parameter, or what a pointer points at
    [[nodiscard]] auto store_destination(const operand& target, const source& src) -> result<place>;
    [[nodiscard]] auto analyze_load(inst_id inst) -> result<operand>;
    // `move x`: reads the binding, then leaves its storage undefined
    [[nodiscard]] auto analyze_move(inst_id inst) -> result<operand>;
    // Fills a slot whose value is gone with `0xaa` in a safe build, so a stale read stands out
    auto               poison_storage(const place& slot) -> void;
    [[nodiscard]] auto analyze_decl_val(inst_id inst, bool as_place) -> result<operand>;
    // Notes the declarations a module initializer's body takes the address of
    auto note_addressed_decls(gsl::span<const inst_id> body) -> void;
    // A global still being resolved, addressed by its declared type alone, none when it can't be
    [[nodiscard]] auto resolving_global(inst_id inst, decl_id decl, const source& src)
        -> result<stdx::option<operand>>;
    // A declaration's value where it is used: a `let mut` global's place, or its value loaded
    [[nodiscard]] auto declaration_use(const operand& value, bool as_place, const source& src)
        -> result<operand>;
    // Modules (modules.cc)
    [[nodiscard]] auto analyze_import(inst_id inst) -> result<operand>;
    [[nodiscard]] auto module_member(const module_ref& m, std::string_view name, const source& src)
        -> result<operand>;
    [[nodiscard]] auto module_decl(const module_ref& m, std::string_view name) const
        -> stdx::option<decl_id>;
    [[nodiscard]] auto analyze_discard(inst_id inst) -> result<operand>;

    // Control flow (control.cc)
    // A runtime array arm as a slice of where it is stored, or of a slot holding it
    [[nodiscard]] auto array_slice(const incoming& arm, const source& src) -> result<operand>;
    [[nodiscard]] auto arm_address(const incoming& arm, const source& src) -> result<gir::value>;
    // The address `v` was loaded from when that load ends the segment, which drops the load.
    // `only_global` takes only a load of a global's address
    [[nodiscard]] auto
    unload(gir::segment& seg, const gir::value& v, sema::type& type, bool only_global = false)
        -> stdx::option<gir::value>;
    // Whether `address` is in a constant global, taken in the function being built
    [[nodiscard]] auto is_constant_global(const gir::value& address) -> bool;
    [[nodiscard]] auto analyze_block(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_loop(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_condbr(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_break(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_repeat(inst_id inst) -> result<operand>;
    // Closure literals `written` reaches via `let` bindings and aggregate fields/returns
    [[nodiscard]] auto closures_reached(ref written) -> std::vector<inst_id>;
    // Reports a returned closure whose environment the returning frame owns
    [[nodiscard]] auto reject_closure_escape(ref written, const operand& value, const source& src)
        -> result<void>;
    // Reports a `return` reached with no function to return from
    [[nodiscard]] auto return_outside_function(const source& src) -> result<operand>;
    [[nodiscard]] auto analyze_ret(inst_id inst) -> result<operand>;
    // Checks the settled return type against an `impl` return's bounds, once per body
    [[nodiscard]] auto check_return_bound(sema::type& ret, const source& src) -> result<void>;
    [[nodiscard]] auto analyze_ret_value(inst_id inst) -> result<operand>;
    // What a compile-time reference refers to, none for any other operand
    [[nodiscard]] auto comptime_referent(const operand& op, const source& src)
        -> result<stdx::option<ip::index>>;
    // Whether this analysis may reach the private fields of a type declared in `enclosing`: in
    // that module, or in an interface's default method for an impl that module writes
    [[nodiscard]] auto may_read_private(const mod::module_t& enclosing) const -> bool {
        if (&enclosing == u_.source.get()) { return true; }
        return impl_ && impl_->entry->owner->source.get() == &enclosing;
    }
    // `a op b` for a struct, union, slice or array, through `builtin`'s comparison interfaces
    // (comparison.cc). None when another path compares them, or reports why it can't.
    [[nodiscard]] auto compare_through_interfaces(tag               t,
                                                  operand&          lhs,
                                                  operand&          rhs,
                                                  stdx::option<ref> lhs_ref,
                                                  stdx::option<ref> rhs_ref,
                                                  const source&     src)
        -> result<stdx::option<operand>>;
    // What a reference refers to, loaded, and any other operand as it is
    [[nodiscard]] auto read_through_reference(const operand& op, const source& src)
        -> result<operand>;
    [[nodiscard]] auto analyze_unreachable(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_block_comptime(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_condbr_comptime(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_eval_branch(inst_id inst) -> result<operand>;
    // A block at compile time, taking a `break` that targets it as its value
    [[nodiscard]] auto run_block(inst_id inst, gsl::span<const inst_id> body) -> result<operand>;
    [[nodiscard]] auto run_loop(inst_id inst) -> result<operand>;
    // Records a loop unrolled into a runtime body until the guard ends
    [[nodiscard]] auto unrolling(inst_id inst) {
        unrolling_.emplace_back<unrolled_loop>(
            {.inst = inst, .runtime_depth = runtime_depth_, .targets = targets_.size()});
        return gsl::finally([this] { unrolling_.pop_back(); });
    }
    // Reports a `break` or `continue` an unrolled loop's runtime copies can't take
    [[nodiscard]] auto unrolled_jump(ref to, bool is_break, const source& src) -> result<void>;
    // Analyzes what follows at compile time until the guard ends
    [[nodiscard]] auto comptime_scope() {
        ++comptime_depth_;
        return gsl::finally([this] { --comptime_depth_; });
    }
    // Counts a runtime branch around what follows until the guard ends
    [[nodiscard]] auto runtime_branch() {
        ++runtime_depth_;
        return gsl::finally([this] { --runtime_depth_; });
    }
    // The runtime branches around here, counting those around the compile-time call it is in
    [[nodiscard]] auto absolute_runtime_depth() const noexcept -> u32 {
        return comp_.runtime_depth_base() + runtime_depth_;
    }
    // Notes the early `break` that gave a used global its value on type errors until the guard ends
    [[nodiscard]] auto break_origin_scope(ref object, const source& src) {
        auto previous{comp_.swap_origin_hint(break_origin_at(object, src))};
        return gsl::finally([this, previous] { DISCARD(comp_.swap_origin_hint(previous)); });
    }
    [[nodiscard]] auto break_origin_at(ref object, const source& src)
        -> stdx::option<compilation::origin_hint>;
    // Keeps errors about an index, not the indexed value, from taking the origin note
    [[nodiscard]] auto without_origin_hint() {
        auto previous{comp_.swap_origin_hint(stdx::none)};
        return gsl::finally([this, previous] { DISCARD(comp_.swap_origin_hint(previous)); });
    }
    // Records the early `break` a declaration's labeled block took for its value
    auto note_break_origin(decl_id decl, gsl::span<const inst_id> value_body) -> void;
    // Reports a runtime need that reached a comptime boundary in a runtime function
    [[nodiscard]] auto at_comptime_boundary(result<operand> value, const source& src)
        -> result<operand>;
    [[nodiscard]] auto known_bool(const operand& op, const source& src) -> result<bool>;
    // The result slot of a runtime `and` / `or`, holding the value its left side decides alone
    [[nodiscard]] auto bool_slot(inst_id inst, bool is_and) -> gir::value;
    // Makes the result slots of the `and` / `or` ops whose left side starts at `inst`
    auto start_bool_ops(inst_id inst) -> void;
    // Whether a branch body ends yielding nothing, like a statement `if`'s arms
    [[nodiscard]] auto yields_nothing(gsl::span<const inst_id> body) const -> bool;
    // Reports an unlabeled loop used as a value, which it never has
    [[nodiscard]] auto reject_unlabeled_loop(ref value, const source& src) -> result<void>;
    // Whether `returned` is an `&` or `^` of a local or parameter, or of a field or element of one
    [[nodiscard]] auto addresses_frame(ref returned) -> bool;
    // Rejects a value leaving this evaluation with an address of memory the evaluation owns
    [[nodiscard]] auto reject_escaping_memory(ip::index value, const source& src) -> result<void>;
    [[nodiscard]] auto is_comptime_param(inst_id param) const -> bool;
    // A runtime condition's value when running it again at compile time knows it
    [[nodiscard]] auto folded_condition(ref cond, const source& src) -> stdx::option<bool>;
    // What `r` computes when run again at compile time, keeping nothing that records, if computable
    [[nodiscard]] auto speculated_value(ref r, const source& src) -> stdx::option<ip::index>;
    [[nodiscard]] auto finish_merge(const std::vector<incoming>& arrivals,
                                    gir::segment_id              merge,
                                    const source&                src) -> result<operand>;
    // Moves the arm's merge jump from its first segment to the conversion's end if branched
    auto               shift_merge_jump(gir::segment_id arm) -> void;
    [[nodiscard]] auto target_of(ref r) -> target&;
    // Whether `r` is a loop being unrolled at runtime, which its jumps leave per iteration
    [[nodiscard]] auto unrolls(ref r) const -> bool;
    auto               arrive(target& t, const operand& value, const source& src) -> void;
    [[nodiscard]] auto condition(const operand& op, const source& src) -> result<gir::value>;
    [[nodiscard]] auto void_value() -> operand;

    // Calls (calls.cc)
    [[nodiscard]] auto analyze_call(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_field_call(inst_id inst) -> result<operand>;
    // A plain function called with arguments a pack was spread into
    [[nodiscard]] auto call_expanded(instance&             target,
                                     std::vector<call_arg> values,
                                     const source&         src,
                                     const source&         callee_src) -> result<operand>;
    // A call whose arguments may expand packs, `f(rest...)`
    [[nodiscard]] auto call_expanding(const operand&       callee,
                                      gsl::span<const ref> args,
                                      gsl::span<const u32> pack_mask,
                                      const source&        src,
                                      const source&        callee_src) -> result<operand>;
    // Calls a function or generic `callee` evaluated to
    [[nodiscard]] auto call_operand(const operand&       callee,
                                    gsl::span<const ref> args,
                                    const source&        src,
                                    const source&        callee_src) -> result<operand>;
    // `s.f()` where `f` is a field holding a plain function
    [[nodiscard]] auto call_through_field(ref                  object_ref,
                                          std::string_view     name,
                                          gsl::span<const ref> args,
                                          gsl::span<const u32> pack_mask,
                                          const source&        src) -> result<operand>;
    // A call through a function value of type `fn`
    [[nodiscard]] auto call_value(const gir::value&            callee,
                                  const sema::types::function& fn,
                                  gsl::span<const ref>         args,
                                  const source&                src) -> result<operand>;
    // The same with its arguments already resolved, as a spread pack's or tuple's are
    [[nodiscard]] auto call_value(const gir::value&            callee,
                                  const sema::types::function& fn,
                                  gsl::span<const call_arg>    args,
                                  const source&                src) -> result<operand>;
    [[nodiscard]] auto check_value_arity(const sema::types::function& fn,
                                         usize                        given,
                                         const source&                src) -> result<void>;
    // The call of a function value with its arguments converted
    [[nodiscard]] auto indirect_call(const gir::value&            callee,
                                     const sema::types::function& fn,
                                     std::vector<gir::value>      values) -> operand;
    // A call of `target`. `through_member` calls a type's function by its name: `T.f(x)`
    [[nodiscard]] auto call_function(instance&            target,
                                     gsl::span<const ref> args,
                                     const source&        src,
                                     const source&        callee_src,
                                     bool                 through_member) -> result<operand>;
    // A call whose `mut?` result takes the mutability its `mut?` argument has
    [[nodiscard]] auto call_following_poly(instance&            target,
                                           std::vector<operand> values,
                                           const source&        src,
                                           bool                 through_member) -> result<operand>;
    // A call of `target` on arguments that match its GIR parameters
    [[nodiscard]] auto
    call_with(instance& target, std::vector<operand> args, const source& src, bool through_member)
        -> result<operand>;

    // Generic calls (generics.cc)
    // The position a generic call writes its argument `i` at, from 1, past a method's receiver
    [[nodiscard]] auto written_arg(usize i) const -> usize;
    // The pattern `g(args...)` spells when `g` makes a type and an argument holds `auto`
    [[nodiscard]] auto ctor_pattern(generic_fn& g, gsl::span<const call_arg> args)
        -> result<stdx::option<sema::type&>>;
    // The type a binding written as `Ctor(auto)` holds. Any other declared type is itself
    [[nodiscard]] auto bound_type(sema::type& declared, const operand& value, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // The instance an untyped literal given to `pattern` takes, such as `.empty`
    [[nodiscard]] auto settled_instance(const sema::types::ctor_pattern& pattern,
                                        stdx::option<const operand&>     literal,
                                        const source& src) -> result<gsl::not_null<sema::type*>>;
    // A local generic's call passes the address of the environment it was called through
    [[nodiscard]] auto call_generic(generic_fn&              g,
                                    std::vector<call_arg>    args,
                                    const source&            src,
                                    const source&            callee_src,
                                    stdx::option<gir::value> env = stdx::none) -> result<operand>;
    [[nodiscard]] auto bind_generic(generic_fn&               g,
                                    gsl::span<const call_arg> args,
                                    const source&             src) -> result<generic_binding>;
    // Why a parameter not written `comptime` is one, none for a written or runtime one
    [[nodiscard]] auto inferred_comptime_reason(const unit& owner,
                                                inst_id     func,
                                                inst_id param) const -> stdx::option<std::string>;
    // Comptime arg value for `name`; reports runtime-only values at the argument site
    [[nodiscard]] auto comptime_argument(const call_arg&           arg,
                                         stdx::option<sema::type&> declared,
                                         const use_site&           use,
                                         const source&             src,
                                         std::string_view          name,
                                         stdx::option<std::string> reason = stdx::none)
        -> result<ip::index>;
    // The narrowest of `i32`, `i64`, `u64`, `i128` and `u128` holding a `comptime_int`
    [[nodiscard]] auto fitted_int_type(ip::index value) -> sema::type&;
    // The type an argument gives an `auto` parameter or return
    [[nodiscard]] auto inferred_type(const operand& arg) -> sema::type&;
    // A parameter type with `auto` behind pointers or references filled from the argument's
    [[nodiscard]] auto matched_type(sema::type& declared, const operand& arg, const source& src)
        -> result<gsl::not_null<sema::type*>>;
    // Reports an argument whose type doesn't implement every interface its parameter's bound names
    [[nodiscard]] auto check_bound(analyzer&         sig,
                                   const impl_bound& bound,
                                   sema::type&       type,
                                   const generic_fn& g,
                                   inst_id           param,
                                   const call_arg&   arg,
                                   const source&     src) -> result<void>;

    // Attributes (attributes.cc)
    [[nodiscard]] auto attribute_items(gsl::span<const inst_id> body)
        -> result<std::vector<attribute_item>>;
    [[nodiscard]] auto attribute_arg_src(ref arg, const source& fallback) const -> const source&;
    [[nodiscard]] auto attribute_value(ref arg, stdx::option<sema::type&> expect, const source& src)
        -> stdx::option<ip::index>;
    [[nodiscard]] auto attribute_bool(const attribute_item& item) -> bool;
    [[nodiscard]] auto attribute_variant(const attribute_item& item,
                                         ref                   arg,
                                         std::string_view enum_name) -> stdx::option<std::string>;
    [[nodiscard]] auto attribute_alignment(const attribute_item& item)
        -> stdx::option<sema::alignment>;
    [[nodiscard]] auto attribute_visibility(const attribute_item& item)
        -> stdx::option<ast::symbol_visibility>;
    [[nodiscard]] auto attribute_features(const attribute_item& item) -> std::vector<std::string>;
    [[nodiscard]] auto attribute_excludes(const attribute_item& item)
        -> stdx::option<sema::excluded_values>;
    // Whether all zero bits are a value of `type`, as a sentinel needs
    [[nodiscard]] auto zero_is_value(const sema::type& type) -> bool;
    [[nodiscard]] auto check_sentinel_element(const sema::type& type, const source& src)
        -> result<void>;
    // The smallest int of 8 to 128 bits every one of an enum's `values` fits, signed if needed
    [[nodiscard]] auto smallest_backing(gsl::span<const big_int> values)
        -> stdx::option<sema::type&>;
    // What an `@[excludes(...)]` leaves a field of `type` to hold, once it fits the field
    [[nodiscard]] auto field_valid_range(const stdx::option<sema::excluded_values>& excludes,
                                         sema::type&                                type,
                                         bool                                       plain_layout,
                                         const source& src) -> stdx::option<sema::valid_range>;
    auto               check_deprecation_message(const attribute_item& item) -> void;
    // Warns that `name`, declared with `attributes` in `owner`, is deprecated, unless nested
    auto warn_deprecated(const mod::module_t&                     owner,
                         const stdx::option<ast::attribute_list>& attributes,
                         std::string_view                         name,
                         const source&                            src) -> void;
    auto warn_deprecated_decl(const unit& owner, decl_id decl, const source& src) -> void;
    auto warn_deprecated_field(sema::type& type, usize index, const source& src) -> void;
    [[nodiscard]] auto quiet_deprecation() const -> bool;
    // The LSP index (index.cc): a name's type, and the declaration a member access reaches
    auto               note_type(inst_id inst, const operand& value) -> void;
    auto               note_type_at(const source& src, const operand& value) -> void;
    [[nodiscard]] auto is_typed(const operand& value) -> bool;
    // The type of an expression that isn't a name, which its last instruction gives
    auto note_expression(ast::node_id node, const operand& value) -> void;
    auto note_resolved_member(const source& src, const operand& member) -> void;
    auto note_member(const source&             src,
                     const mod::module_t&      owner,
                     ast::node_id              name,
                     stdx::option<sema::type&> type) -> void;
    auto note_member_decl(const source& src, const unit& owner, decl_id decl) -> void;
    // The declaration of the method `fn` is an instance of, named at `src`
    auto note_method(const source& src, const instance& fn) -> void;
    // The interface method whose signature is `func`, named at `src`
    auto note_interface_method(const source& src, const unit& owner, inst_id func) -> void;
    // What the constant `decl` declares evaluated to, when it's a value hover can show
    auto note_value(ast::node_id decl, const operand& value) -> void;
    // Types a name, which the pass over a generic's declared bounds takes from an instance
    auto index_type(ast::node_id name, sema::type& type) -> void;
    // Whether this body is one of a generic function's or type constructor's instances
    [[nodiscard]] auto in_instance() const noexcept -> bool;
    // Types the `.name` at `at` as what its use expects, which is what completion offers there
    auto note_expected(const source& at, sema::type& expected) -> void;
    // The same for each `.name` among a call's `args`, for a call that goes no further
    auto note_expected_arguments(gsl::span<const gsl::not_null<sema::type*>> params,
                                 gsl::span<const ref>                        args) -> void;
    auto note_field(const source& src, sema::type& type, usize index) -> void;
    // The `.name` the initializer `init` gives the field `index` of `type` with
    auto note_init_field(inst_id init, std::string_view name, sema::type& type, usize index)
        -> void;
    // A variant of `enum_type` named at `src`
    auto note_variant(const source& src, sema::type& enum_type, std::string_view name) -> void;
    // A field's or variant's declared name, found under the cursor with its type
    auto note_declared_name(ast::node_id name, sema::type& type) -> void;
    // A reference to a `@[testing]` function, which only a test or another one may call directly
    [[nodiscard]] static auto testing_name(const unit& owner, decl_id decl)
        -> stdx::option<std::string>;
    // What `decl` restricts its uses under, when it's a `@[testing]` function or an alias of one
    [[nodiscard]] auto testing_use_name(const unit& owner, decl_id decl, const operand& value)
        -> stdx::option<std::string>;
    [[nodiscard]] auto check_testing_use(std::string_view name, bool called, const source& src)
        -> result<void>;
    // Checks a use of the reference `inst` made, when it names a `@[testing]` function
    [[nodiscard]] auto check_testing_ref(inst_id inst, bool called) -> result<void>;
    [[nodiscard]] auto in_testing_context() const -> bool;
    // Whether `src` is written inside something only test builds compile
    [[nodiscard]] auto written_in_test_only(const source& src) const -> bool;
    auto check_visibility_linkage(gsl::span<const attribute_item> items, const attribute_site& site)
        -> void;
    auto report_misplaced(const attribute_item& item, const attribute_site& site) -> void;

    // Builtins (builtins.cc)
    [[nodiscard]] auto analyze_builtin(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_type_of(inst_id inst) -> result<operand>;

    // Reflection (reflection.cc)
    // A generic's own attributes, an error when one reads its parameters
    [[nodiscard]] auto generic_attributes(generic_fn& g, const source& src)
        -> result<sema::resolved_attributes>;
    [[nodiscard]] auto builtin_type_info(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto type_info(sema::type&                                    type,
                                 stdx::option<const sema::resolved_attributes&> declared,
                                 const source& src) -> result<ip::index>;
    [[nodiscard]] auto function_info(sema::type&                                    type,
                                     stdx::option<const sema::resolved_attributes&> declared,
                                     const source& src) -> result<ip::index>;
    [[nodiscard]] auto enum_info(sema::type& type, const source& src) -> result<ip::index>;
    [[nodiscard]] auto struct_info(sema::type& type, const source& src) -> result<ip::index>;
    [[nodiscard]] auto union_info(sema::type& type, const source& src) -> result<ip::index>;
    // A prelude struct `type_name` with the given fields set
    [[nodiscard]] auto info_struct(std::string_view            type_name,
                                   gsl::span<const info_field> fields,
                                   const source&               src) -> result<ip::index>;
    // `builtin.TypeInfo` with `tag` active, a void payload when none is given
    [[nodiscard]] auto info_union(std::string_view        tag,
                                  stdx::option<ip::index> payload,
                                  const source&           src) -> result<ip::index>;
    [[nodiscard]] auto info_variant(std::string_view enum_name,
                                    std::string_view variant,
                                    const source&    src) -> result<ip::index>;
    [[nodiscard]] auto info_slice(std::string_view       elem_name,
                                  std::vector<ip::index> elements,
                                  const source&          src) -> result<ip::index>;
    [[nodiscard]] auto info_name(std::string_view name) -> ip::index;
    // A `[]type` of `types`
    [[nodiscard]] auto info_types(gsl::span<const gsl::not_null<sema::type*>> types) -> ip::index;
    [[nodiscard]] auto info_bool(bool value) -> ip::index;
    [[nodiscard]] auto info_int(u64 value, sema::type& type) -> ip::index;
    // The `Option` prelude struct `type_name` declares `field` as, holding `value` or empty
    [[nodiscard]] auto info_option(std::string_view        type_name,
                                   std::string_view        field,
                                   stdx::option<ip::index> value,
                                   const source&           src) -> result<ip::index>;
    // An alignment as `Option(usize)`, empty for a type's natural alignment
    [[nodiscard]] auto info_alignment(std::string_view              type_name,
                                      stdx::option<sema::alignment> alignment,
                                      const source&                 src) -> result<ip::index>;
    // Field `index`'s default folded at compile time, none when it has none or it doesn't fold
    [[nodiscard]] auto field_default_value(sema::type& type, usize index, const source& src)
        -> result<stdx::option<ip::index>>;
    [[nodiscard]] auto builtin_bit_size(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A file's bytes as a constant `[N:0]u8`, read through the context's cache
    [[nodiscard]] auto builtin_embed(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_type_name(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_tag_name(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The value `body` yields, analyzed without emitting anything that would run
    [[nodiscard]] auto unevaluated(gsl::span<const inst_id> body) -> result<operand>;
    [[nodiscard]] auto builtin_compile_error(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_compile_log(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A message argument's text, its string literal or the string it folds to at compile time
    [[nodiscard]] auto builtin_message(std::string_view     name,
                                       gsl::span<const ref> args,
                                       const source&        src) -> result<std::string>;
    [[nodiscard]] auto builtin_export(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_src(const source& src) -> result<operand>;
    // A `builtin.SourceLocation` of `at` in this body's file, in the enclosing function
    [[nodiscard]] auto location_value(source_location at, const source& src) -> result<operand>;
    // What a call at `src` passes a tracked callee: this body's own caller when it is tracked too
    [[nodiscard]] auto call_location(const source& src) -> result<operand>;
    // The leftmost operand of the call at `src`, where its location is reported
    [[nodiscard]] auto call_start(const source& src) const -> source;
    // A tracked body's runtime caller location, which its test builtins pass their handlers
    [[nodiscard]] auto tracked_location() const -> stdx::option<gir::value>;
    [[nodiscard]] auto builtin_entry_test_runner(const source& src) -> result<operand>;
    [[nodiscard]] auto builtin_test_functions(const source& src) -> result<operand>;
    // Reports an entry builtin used outside the program's entry code
    [[nodiscard]] auto require_start(std::string_view name, const source& src) -> result<void>;
    // A statement's value, which must be void or a `@[discardable]` call's
    [[nodiscard]] auto analyze_unused(inst_id inst) -> result<operand>;
    // A failed `@expect` reports and goes on, a failed `@require` stops
    [[nodiscard]] auto comptime_expect(gsl::span<const ref> args, const source& src, bool require)
        -> result<operand>;
    [[nodiscard]] auto builtin_skip(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // Calls the skip handler, then leaves the test, or the `@[testing]` helper for good
    [[nodiscard]] auto emit_skip(const gir::value& message, const source& src) -> result<operand>;
    // The function an `@export` argument names, none for anything else
    [[nodiscard]] auto export_target(ref arg, const source& src) -> result<stdx::option<instance&>>;
    // The text a known string constant holds
    [[nodiscard]] auto known_text(ip::index value) -> stdx::option<std::string>;
    [[nodiscard]] auto builtin_limit(gsl::span<const ref> args, const source& src, eval_limit which)
        -> result<operand>;
    // Reports a builtin call given other than `wanted` arguments
    [[nodiscard]] auto expect_arity(gsl::span<const ref> args, usize wanted, const source& src)
        -> result<void>;
    // Reports a builtin call given fewer than `least` or more than `most` arguments
    [[nodiscard]] auto
    expect_arity(gsl::span<const ref> args, usize least, usize most, const source& src)
        -> result<void>;
    [[nodiscard]] auto builtin_layout(gsl::span<const ref> args, const source& src, bool size)
        -> result<operand>;
    // Reports an assertion whose condition is known to fail
    [[nodiscard]] auto static_assert_failed(gsl::span<const ref> args,
                                            const source&        src,
                                            bool                 verify) -> result<operand>;
    [[nodiscard]] auto builtin_assert(gsl::span<const ref> args, const source& src, bool verify)
        -> result<operand>;
    // A type builtin's descriptor argument as the prelude's `info_name`, known at compile time
    [[nodiscard]] auto descriptor(gsl::span<const ref> args,
                                  std::string_view     builtin_name,
                                  std::string_view     info_name,
                                  const source&        src) -> result<ip::index>;
    // A descriptor built from its fields given in order, the trailing defaulted ones optional
    [[nodiscard]] auto positional_descriptor(gsl::span<const ref>  args,
                                             stdx::option<operand> first,
                                             std::string_view      builtin_name,
                                             sema::type&           info,
                                             const source&         src) -> result<ip::index>;
    [[nodiscard]] auto builtin_int_type(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_float_type(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A memory builtin's buffer taken apart: its first byte, element count and element size
    struct mem_view {
        gir::value data;
        gir::value count;
        // The destination's size in bytes, computed before the source is read
        stdx::option<gir::value> bytes;
        // The element type, which an untyped `.{...}` source takes
        stdx::option<sema::type&> elem{};
    };

    // Inline assembly (asm.cc)
    [[nodiscard]] auto analyze_asm(inst_id inst) -> result<operand>;
    // Reports an `asm` whose options, constraints, operands or template don't fit together
    [[nodiscard]] auto check_asm_form(const source& src) -> result<void>;
    // Reports an asm operand `text` of a type with no size to hold in a register
    [[nodiscard]] auto require_register_type(sema::type&      type,
                                             std::string_view role,
                                             std::string_view text,
                                             const source&    src) -> result<void>;

    // Why a store into `lhs`, which resolved to `target`, can't write
    [[nodiscard]] auto read_only_target(ref lhs, const operand& target) -> std::string;
    // Reports a copy into a slice range whose lengths or element types don't match statically
    [[nodiscard]] auto
    check_range_copy(inst_id view, ref from_ref, const operand& from, const source& src)
        -> result<void>;
    // Memory builtins (math.cc)
    [[nodiscard]] auto analyze_mem_view(inst_id inst) -> result<operand>;
    // A buffer taken apart into its data, element count and, for a destination, byte count
    [[nodiscard]] auto buffer_view(ref arg_ref, const operand& given, u32 role, const source& src)
        -> result<mem_view>;
    [[nodiscard]] auto byte_count(const gir::value& count, usize elem_bytes) -> gir::value;
    // `@memcpy`, `@memmove` and `@memset`
    [[nodiscard]] auto builtin_mem(syntax::builtin_t    which,
                                   gsl::span<const ref> args,
                                   const source&        src) -> result<operand>;

    // Math builtins (math.cc)
    [[nodiscard]] auto builtin_bit_count(syntax::builtin_t    which,
                                         gsl::span<const ref> args,
                                         const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_abs(gsl::span<const ref> args, const source& src) -> result<operand>;
    [[nodiscard]] auto builtin_mul_add(gsl::span<const ref> args, const source& src)
        -> result<operand>;

    // `@addWithOverflow` and the others, a tuple of the wrapped result and whether it overflowed
    [[nodiscard]] auto builtin_overflow(syntax::builtin_t    which,
                                        gsl::span<const ref> args,
                                        const source&        src) -> result<operand>;
    // The `.{ result, overflowed }` of known operands, none unless both are known
    [[nodiscard]] auto fold_overflow(syntax::builtin_t which,
                                     const operand&    lhs,
                                     const operand&    rhs,
                                     sema::type&       wrapped,
                                     const source&     src) -> result<stdx::option<operand>>;

    // Weights a two-way branch by the hints its sides start with
    auto               apply_branch_hints(gir::instruction&        branch,
                                          gsl::span<const inst_id> on_true,
                                          gsl::span<const inst_id> on_false) const -> void;
    [[nodiscard]] auto builtin_branch_hint(inst_id              inst,
                                           gsl::span<const ref> args,
                                           const source&        src) -> result<operand>;
    // Whether runtime safety checks are emitted here, which `@setRuntimeSafety` scopes to a body
    [[nodiscard]] auto runtime_safety() const -> bool;
    [[nodiscard]] auto builtin_set_runtime_safety(gsl::span<const ref> args, const source& src)
        -> result<operand>;

    // `@Pointer`, `@Reference`, `@Slice` and `@Array` from their descriptors
    [[nodiscard]] auto builtin_shaped_type(syntax::builtin_t    which,
                                           gsl::span<const ref> args,
                                           const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_fn_type(gsl::span<const ref> args, const source& src)
        -> result<operand>;

    // A field name argument known at compile time, none when it isn't
    [[nodiscard]] auto field_name_arg(ref arg, const source& src)
        -> result<stdx::option<std::string>>;
    // `@hasField`, `@fieldType`, `@fieldDefault`, `@offsetOf` and `@bitOffsetOf`
    [[nodiscard]] auto builtin_field_query(syntax::builtin_t    which,
                                           gsl::span<const ref> args,
                                           const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_field_parent_ptr(gsl::span<const ref> args, const source& src)
        -> result<operand>;

    // The wrapper a declaration's parser made for a call writing `written` of its arguments
    [[nodiscard]] auto default_wrapper(const unit&            owner,
                                       decl_id                decl,
                                       usize                  written,
                                       stdx::option<nominal&> scope,
                                       const source&          src) -> result<stdx::option<operand>>;

    // The type an argument a pack takes has, an untyped number taking a concrete one
    [[nodiscard]] auto pack_element_type(const operand& arg) -> sema::type&;
    // Why a callable argument doesn't match an `impl Fn(...)` pattern, none when it does
    [[nodiscard]] auto callable_mismatch(const sema::type& pattern, const operand& arg)
        -> stdx::option<std::string>;

    // A range used as a value: the array of the values it takes, of `elem` if given
    [[nodiscard]] auto range_value(inst_id inst, stdx::option<sema::type&> elem, const source& src)
        -> result<operand>;

    // Runs the operand's `branch` at compile time, on compile-time memory holding it
    [[nodiscard]] auto
    comptime_flow(ref operand_ref, const operand& op, const unwrap_shape& shape, const source& src)
        -> result<flow_result>;

    // A comparison of an integer with an untyped number outside its type, known whatever the value
    [[nodiscard]] auto compare_out_of_range(const binary_info& info,
                                            const operand&     lhs,
                                            const operand&     rhs) -> stdx::option<bool>;
    // `+` or a comparison of two known strings, none for anything else
    [[nodiscard]] auto string_binary(const binary_info& info,
                                     const operand&     lhs,
                                     const operand&     rhs) -> stdx::option<ip::index>;
    // A binary operator of an inferred cast and an untyped value, once its type is known
    [[nodiscard]] auto binary_as(inst_id inst, sema::type& target, const source& src)
        -> result<operand>;

    // Atomics (atomics.cc)
    [[nodiscard]] auto builtin_atomic(syntax::builtin_t    which,
                                      gsl::span<const ref> args,
                                      const source&        src) -> result<operand>;
    // The argument at `index`, a variant of the `builtin` module's enum `prelude`
    [[nodiscard]] auto atomic_enum_arg(syntax::builtin_t    which,
                                       gsl::span<const ref> args,
                                       usize                index,
                                       std::string_view     prelude,
                                       std::string_view     what,
                                       const source&        src) -> result<atomic_choice>;
    // The scalar forms of the math builtins, on operands already analyzed
    [[nodiscard]] auto bit_count_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    // `@byteSwap` and `@bitReverse`, which keep the operand's type
    [[nodiscard]] auto reverse_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    [[nodiscard]] auto abs_of(const operand& arg, const source& src) -> result<operand>;
    [[nodiscard]] auto binary_math_of(syntax::builtin_t which,
                                      const operand&    lhs,
                                      const operand&    rhs,
                                      const source&     src) -> result<operand>;
    [[nodiscard]] auto untyped_division(syntax::builtin_t which,
                                        const big_int&    lhs,
                                        const big_int&    rhs,
                                        sema::type&       type,
                                        const source&     src) -> result<operand>;
    [[nodiscard]] auto float_math_of(syntax::builtin_t which, const operand& arg, const source& src)
        -> result<operand>;
    // `function(x)` in `type`'s format: exact where IEEE rounds it, else compiler_rt's kernel run
    // at compile time, so the fold is what the call computes at runtime. `comptime_float` is f128
    [[nodiscard]] auto
    fold_math(math_function function, f128 x, sema::type& type, const source& src) -> result<f128>;
    [[nodiscard]] auto mul_add_of(sema::type&              type,
                                  gsl::span<const operand> values,
                                  const source&            src) -> result<operand>;
    // One lane of a math builtin applied to a vector
    [[nodiscard]] auto math_lane(syntax::builtin_t        which,
                                 gsl::span<const operand> lanes,
                                 sema::type&              lane,
                                 const source&            src) -> result<operand>;
    // A math builtin applied lane by lane, `declared` naming `@mulAdd`'s type
    [[nodiscard]] auto vector_math(syntax::builtin_t         which,
                                   std::vector<operand>      values,
                                   stdx::option<sema::type&> declared,
                                   const source&             src) -> result<operand>;
    // `@min`, `@max` and the division builtins, whose operands meet at their peer type
    [[nodiscard]] auto builtin_binary_math(syntax::builtin_t    which,
                                           gsl::span<const ref> args,
                                           const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_float_math(syntax::builtin_t    which,
                                          gsl::span<const ref> args,
                                          const source&        src) -> result<operand>;
    // `@Vector(n, T)` or `@Vector(desc)`
    [[nodiscard]] auto builtin_vector_type(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@targetOs`, `@targetArch`, `@targetAbi` and `@targetFamily` as the prelude's enums
    [[nodiscard]] auto builtin_target(syntax::builtin_t which, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_panic(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_implements(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // Whether a type is an instance the type constructor in `args[1]` made
    [[nodiscard]] auto builtin_instance_of(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A runtime `@assert` or `@verify`, a call to the handler where the condition fails
    [[nodiscard]] auto builtin_llvm_intrinsic(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // Reports a type among `args`, which a math or target builtin takes only as values
    [[nodiscard]] auto reject_type_arguments(syntax::builtin_t    which,
                                             gsl::span<const ref> args,
                                             const source&        src) -> result<void>;
    [[nodiscard]] auto builtin_return_address(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_comptime_alloc(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    [[nodiscard]] auto builtin_comptime_free(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // Reports a builtin that only compile-time code may call
    [[nodiscard]] auto require_comptime_code(std::string_view what, const source& src)
        -> result<void>;
    [[nodiscard]] auto builtin_entry_main(const source& src) -> result<operand>;
    // An entry point whose body made a parameter compile-time, reported with why
    [[nodiscard]] auto entry_runtime_params(operand entry, std::string_view name)
        -> result<operand>;
    // The field name a `@field` argument holds, known at compile time
    [[nodiscard]] auto field_name_of(ref name_ref, const source& src) -> result<std::string_view>;
    [[nodiscard]] auto builtin_field(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@tagName` of a value known only at runtime, tested against each name in turn
    [[nodiscard]] auto runtime_tag_name(const operand& value,
                                        sema::type&    type,
                                        sema::type&    name_type,
                                        const source&  src) -> result<operand>;
    // The builtin's name in a call to it, where its checks are located
    [[nodiscard]] auto builtin_name_source(const source& src) -> source;
    [[nodiscard]] auto builtin_name_location(const source& src) -> source_location;
    // A builtin's message, running a deferred one's body here, none where that body jumps away
    [[nodiscard]] auto message_operand(ref r, const source& src) -> result<stdx::option<operand>>;
    // A message as the `[]u8` a handler takes
    [[nodiscard]] auto message_text(const operand&   op,
                                    std::string_view builtin_name,
                                    const source&    src) -> result<gir::value>;
    // The text of a builtin's message argument where it is known at compile time
    [[nodiscard]] auto known_message(gsl::span<const ref> args, usize index, const source& src)
        -> stdx::option<std::string>;
    // A runtime assertion whose message is computed only on its failure path
    [[nodiscard]] auto
    assert_with_message(const operand& cond, ref message, const source& src, bool verify)
        -> result<operand>;
    // Branches to a failure path where `checked` doesn't hold and computes the message there
    [[nodiscard]] auto failure_branch(gir::value       checked,
                                      ref              message,
                                      std::string_view builtin_name,
                                      const source&    src) -> result<failure_path>;
    // `@expect` / `@require` whose message is computed only on its failure path
    [[nodiscard]] auto
    expect_with_message(gir::value checked, ref message, const source& src, bool require)
        -> result<operand>;
    // `@expect` / `@require`, a test check whose failure calls a weak handler
    [[nodiscard]] auto builtin_expect(gsl::span<const ref> args, const source& src, bool require)
        -> result<operand>;
    // `@fail`, a `@require` that always fails, which nothing after it follows
    [[nodiscard]] auto builtin_fail(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // A test check's operands: its condition, where it is written, and its message
    [[nodiscard]] auto check_operands(gir::value checked, gir::value message, const source& src)
        -> std::vector<gir::value>;
    // Fails the running test with `message`, as a failed `@require` does, and ends the segment
    [[nodiscard]] auto fail_test(gir::value message, const source& src) -> result<void>;
    [[nodiscard]] auto runtime_assert(gsl::span<const ref> args, const source& src, bool verify)
        -> result<operand>;
    [[nodiscard]] auto builtin_trap(const source& src) -> result<operand>;
    // `@cVaStart`, `@cVaArg`, `@cVaCopy` and `@cVaEnd` on caller-provided `va_list` storage
    [[nodiscard]] auto builtin_c_va(syntax::builtin_t    which,
                                    gsl::span<const ref> args,
                                    const source&        src) -> result<operand>;
    [[nodiscard]] auto builtin_as(inst_id inst, gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@as(T, x)` with its target known
    [[nodiscard]] auto as_to(sema::type& target, ref value_ref, const source& src)
        -> result<operand>;
    // Why `@as` can't narrow a runtime `from` to `target`, naming the builtin that can
    [[nodiscard]] auto narrowing_as(const sema::type& from, const sema::type& target)
        -> std::string;
    // Casts and conversions (casts.cc)
    [[nodiscard]] auto builtin_cast(inst_id              inst,
                                    syntax::builtin_t    which,
                                    gsl::span<const ref> args) -> result<operand>;
    // A one-argument cast given its target, or the cast's own fallback when none is known
    [[nodiscard]] auto cast_target_inferred(cast_ref cast, stdx::option<sema::type&> target)
        -> result<operand>;
    [[nodiscard]] auto
    apply_cast(inst_id inst, syntax::builtin_t which, sema::type& target, ref operand_ref)
        -> result<operand>;
    // Whether a runtime body folds the cast of a known operand instead of emitting it
    [[nodiscard]] static auto folds_whole(syntax::builtin_t which,
                                          const sema::type& from,
                                          const sema::type& target) noexcept -> bool;
    [[nodiscard]] auto        fold_cast(syntax::builtin_t which,
                                        ip::index         index,
                                        const sema::type& from,
                                        sema::type&       target,
                                        const source&     src,
                                        const source&     operand_src) -> result<operand>;
    [[nodiscard]] auto        unary_cast(inst_id inst, syntax::builtin_t which, ref operand_ref)
        -> result<operand>;
    [[nodiscard]] auto slice_from_ptr(inst_id inst, ref ptr_ref, ref len_ref) -> result<operand>;
    // A cast's operand, read through a reference
    [[nodiscard]] auto cast_operand(ref operand_ref, const source& src) -> result<operand>;
    // A lane-by-lane conversion between vectors of as many lanes
    [[nodiscard]] auto vector_cast(syntax::builtin_t which,
                                   const operand&    value,
                                   sema::type&       target,
                                   const source&     src,
                                   const source&     operand_src) -> result<operand>;
    [[nodiscard]] auto
    cast_value(gir::instruction_kind kind, const gir::value& from, sema::type& target) -> operand;
    [[nodiscard]] auto check_bit_cast(const sema::type& from,
                                      const sema::type& target,
                                      const source&     src) -> result<void>;
    // The bits `@bitCast` reinterprets in a `t`, none for a type with no fixed bit layout
    [[nodiscard]] auto bit_width(const sema::type& t) const -> stdx::option<u64>;
    // A known value's bits as one integer of its bit width, laid out as `@bitCast` reads it
    [[nodiscard]] auto bits_of(ip::index value, const sema::type& type, const source& src)
        -> result<big_int>;
    // Refuses bits that would leave a packed struct's field null or outside its enum
    [[nodiscard]] auto check_field_bits(const big_int&   bits,
                                        sema::type&      type,
                                        std::string_view name,
                                        const source&    src) -> result<void>;
    // The safe-build checks that a packed struct at `whole` holds valid enums and references
    [[nodiscard]] auto packed_fields_guard(const place& whole, const source& src) -> result<void>;
    // Panics in a safe build unless an exhaustive enum's `value` is one of its variants
    [[nodiscard]] auto enum_value_guard(const gir::value& value, const source& src) -> result<void>;
    [[nodiscard]] auto value_of_bits(const big_int& bits, sema::type& type, const source& src)
        -> result<ip::index>;
    // Where lane `i` of `len` lanes `width` bits wide lies, by the target's byte order
    [[nodiscard]] auto lane_offset(usize i, usize len, u64 width) const -> u64;
    // The one byte every byte of a known scalar is, which a `@memset` may fill with
    [[nodiscard]] auto fill_byte(ip::index value, const sema::type& elem, const source& src)
        -> result<stdx::option<u8>>;
    // Stores `value` into each element of a `@memset` destination
    [[nodiscard]] auto fill_each(const mem_view& dest, sema::type& elem, const gir::value& value)
        -> result<void>;
    // Panics unless the integer fits the target, where the cast could lose it
    [[nodiscard]] auto int_cast_guard(const gir::value& value,
                                      const sema::type& target,
                                      const source&     src) -> result<void>;
    // Panics unless an integer cast to an enum landed on one of its variants
    [[nodiscard]] auto
    enum_cast_guard(const operand& cast, const gir::value& from, ref operand_ref, const source& src)
        -> result<void>;
    // Where a cast's operand is written in the call
    [[nodiscard]] auto cast_operand_src(inst_id call, ref operand_ref) const -> source;
    // Where a builtin call's argument is written, none when the call has no such argument
    [[nodiscard]] auto arg_src(const source& call_src, usize index) const -> stdx::option<source>;
    [[nodiscard]] auto builtin_this(const source& src) -> result<operand>;
    // Resolves what `@sizeOf(type)` needs, reporting a layout that depends on itself
    [[nodiscard]] auto layout_ready(sema::type& type, const source& src) -> result<void>;
    // `p + n`'s type, keeping only the alignment the step leaves `p`'s address
    [[nodiscard]] auto stepped_pointer(sema::type&    ptr_type,
                                       const operand& count,
                                       const source&  src) -> result<gsl::not_null<sema::type*>>;
    // `op` as `target`, a pointer or slice like it at a smaller alignment, none otherwise
    [[nodiscard]] auto
    lowered_alignment(const operand& op, sema::type& from, sema::type& target, const source& src)
        -> result<stdx::option<operand>>;
    // An `align(n)`'s `n`, or the pointee's own alignment without one
    [[nodiscard]] auto effective_alignment(sema::type&                   pointee,
                                           stdx::option<sema::alignment> alignment,
                                           const source& src) -> result<sema::alignment>;
    // Rejects a known address, or panics on a runtime one, not aligned for `target`'s pointee
    [[nodiscard]] auto align_cast_guard(stdx::option<gir::value> ptr,
                                        stdx::option<ip::index>  known,
                                        const sema::type&        from,
                                        const sema::type&        target,
                                        const source&            src) -> result<void>;

    // Comptime knownness
    // The operand's comptime value, or the runtime need when it has none
    [[nodiscard]] auto require_comptime(const operand& op, const source& src) -> result<ip::index>;
    // The integer a compile-time-known value holds, reporting one that is `undefined`
    [[nodiscard]] auto require_comptime_int(const operand& op, const source& src)
        -> result<big_int>;
    // `r` evaluated at compile time, running its instructions again when they were runtime
    [[nodiscard]] auto reevaluate(ref r, const source& src) -> result<operand>;

    // Declarations (decls.cc)
    // Whether the declaration's value is a type it declares: `const P = struct { ... }`
    [[nodiscard]] auto declares_type(const decl& d) const -> bool;
    // A module-level or member declaration's GIR symbol
    [[nodiscard]] auto global_symbol(decl_id decl, const source& src) -> result<std::string>;
    [[nodiscard]] auto analyze_global(decl_id                          decl,
                                      const operand&                   value,
                                      stdx::option<sema::type&>        declared,
                                      const sema::resolved_attributes& attrs,
                                      const source&                    src) -> result<operand>;
    // The type a global's initializer is given: the function's own when a callable holds one
    [[nodiscard]] auto callable_init_type(const ip::value& init, sema::type& type) -> sema::type&;
    // Folds a module-level declaration's own attributes once its value is known
    [[nodiscard]] auto decl_attributes(const decl& d, const operand& value)
        -> result<sema::resolved_attributes>;

    // GIR glue (emit.cc)
    [[nodiscard]] auto is_comptime() const noexcept -> bool {
        return !gir_fn_ || comptime_depth_ > 0;
    }
    [[nodiscard]] auto require_runtime(const source& src) -> result<void>;
    [[nodiscard]] auto constant(ip::index value, sema::type& type) -> gir::value;
    [[nodiscard]] auto builder() -> gir::builder& { return builder_; }
    [[nodiscard]] auto terminated() const -> bool;
    auto               switch_to(gir::segment_id seg) -> void;
    [[nodiscard]] auto new_segment() -> gir::segment_id;
    auto               emit_goto(gir::segment_id seg) -> void;
    auto               set_location(const source& src) -> void;

    [[nodiscard]] auto src_of(inst_id inst) const -> const source& { return mod().src_of(inst); }
    [[nodiscard]] auto mod() const -> const module_t& { return *u_.uir; }
    [[nodiscard]] auto record(inst_id inst) const -> record_reader {
        return record_reader{mod(), mod().data_of(inst).pl.extra};
    }
    [[nodiscard]] auto interned_type(sema::type& t) -> ip::index;
    [[nodiscard]] auto builtin(sema::type_kind kind) -> sema::type& {
        return comp_.ctx().get_builtin_resolved_type(kind);
    }

    // `yield x` in a `gen fn`, which suspends until it's resumed or cancelled
    [[nodiscard]] auto analyze_gen_yield(inst_id inst) -> result<operand>;
    // A generator's body ends: it records that it finished and gives `.none`
    auto finish_generator() -> void;
    // An `async fn`'s body returns `output`: it records that it finished and gives it ready
    [[nodiscard]] auto finish_async(const operand& output, const source& src) -> result<void>;
    // Stores the finished state in the frame
    auto mark_finished() -> void;
    // `x.await` in an `async fn`, which polls `x` and suspends while it's pending
    [[nodiscard]] auto analyze_await_future(inst_id inst) -> result<operand>;
    // The fix adding a missing `.await` to a future written where its output is wanted
    [[nodiscard]] auto
    await_fixes(sema::type& from, const sema::type& target, const use_site& site, const source& src)
        -> result<std::vector<diagnostic_fix>>;
    // Whether `t` is a `builtin.Stream`, a `dyn Stream` included
    [[nodiscard]] auto is_stream(sema::type& t, const source& src) -> result<bool>;
    // A `for` with `.await`'s iterables: each one it can walk, and a stream among them
    [[nodiscard]] auto analyze_await_iterables(inst_id inst) -> result<operand>;
    // The fix writing `.await` after a plain `for`'s captures, which a stream needs
    [[nodiscard]] auto for_await_fixes(const source& src) -> std::vector<diagnostic_fix>;
    // A `dyn builtin.Future`'s output, none for a `dyn` of another interface
    [[nodiscard]] auto future_output_of(const sema::types::dyn_t& dyn, const source& src)
        -> stdx::option<sema::type&>;
    // An `async fn`'s errdefer capture on a failure path: `.some(residual)`
    [[nodiscard]] auto analyze_some_residual(inst_id inst) -> result<operand>;
    // Its capture when it's cancelled: `.none`
    [[nodiscard]] auto analyze_cancel_residual(inst_id inst) -> result<operand>;
    // A generator may hold addresses into itself, so a whole one is never copied out of a place
    [[nodiscard]] auto reject_pinned_copy(const sema::type& type, const source& src)
        -> result<void>;
    // `@resume(frame, cancelling)`
    [[nodiscard]] auto builtin_resume(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // `@resume` of a frame made at compile time
    [[nodiscard]] auto comptime_resume(const operand&       frame,
                                       generator_info&      gen,
                                       gsl::span<const ref> args,
                                       const source&        src) -> result<operand>;
    // Hands `value` back from a compile-time frame's body, and tells whether the body goes on
    [[nodiscard]] auto comptime_suspend(const operand&           value,
                                        gsl::span<const inst_id> cancel_body,
                                        bool                     cleanup) -> result<bool>;
    // `.await` in a compile-time frame's body, polling the future at compile time
    [[nodiscard]] auto comptime_await(ref                      operand_ref,
                                      bool                     in_place,
                                      gsl::span<const inst_id> cancel_body,
                                      bool                     cleanup,
                                      const source&            src) -> result<operand>;
    // What a `yield` hands back: `.some(yielded)`, or a stream's `.ready(.some(yielded))`
    [[nodiscard]] auto yielded_value(generator_info& gen, const operand& yielded, const source& src)
        -> result<operand>;
    // The `Generator` or `AsyncFrame` value of the compile-time frame `id`
    [[nodiscard]] auto comptime_frame_value(generator_info& gen, u32 id) -> operand;

  private:
    compilation&          comp_;
    const unit&           u_;
    stdx::option<decl_id> declaring_;
    // The declaration a module-level literal took, which any further literal in it is named for
    stdx::option<decl_id> declared_;
    stdx::option<decl_id> statement_;
    // Whether a written type is being evaluated, where a bodyless signature is a function type
    bool                                           typing_{false};
    stdx::option<instance&>                        fn_;
    stdx::option<gir::function&>                   gir_fn_;
    gir::builder                                   builder_;
    ankerl::unordered_dense::map<inst_id, operand> values_;
    // Instructions whose analysis failed, so a later read is poisoned rather than unsupported
    ankerl::unordered_dense::set<inst_id> failed_;
    // Result slots an inner `and` / `or` already made for the ones it is the left side of
    ankerl::unordered_dense::map<inst_id, gir::value> bool_slots_;
    std::vector<target>                               targets_;
    std::vector<pending_merge>                        merges_;
    std::vector<std::vector<operand>>                 packs_;
    // The instructions `reevaluate` is running again, innermost last
    std::vector<inst_id>                                                  reevaluating_;
    std::vector<propagation>                                              propagations_;
    ankerl::unordered_dense::map<inst_id, stdx::option<returned_failure>> failures_;
    // The loops being unrolled into a runtime body, innermost last
    std::vector<unrolled_loop>                      unrolling_;
    ankerl::unordered_dense::map<inst_id, mem_view> mem_views_;
    // The length of each runtime slice whose bounds are known, which a range copy checks
    ankerl::unordered_dense::map<inst_id, u64> known_slice_lengths_;
    // The runtime references a written `&` made in this body, by temporary
    ankerl::unordered_dense::set<usize> written_refs_;
    // The types an inferred return type meets, when collecting them
    stdx::option<std::vector<gsl::not_null<sema::type*>>> collected_returns_;
    // The generator whose body this is, analyzed to suspend at each `yield`
    stdx::option<generator_info&> generating_{};
    // A compile-time frame's body, the `&mut Context` its last resume gave, and its cancelling
    bool                    frame_body_{false};
    stdx::option<ip::index> frame_context_{};
    bool                    frame_cancelling_{false};
    bool                    frame_cancelled_{false};
    bool                    return_bound_checked_{false};
    // The `@branchHint` leading each body being analyzed, innermost last
    std::vector<stdx::option<inst_id>> body_hints_;
    // The next body is a block statement among others, which no `@branchHint` leads
    bool hintless_body_{false};
    // The next call goes through a local binding, which takes no declaration's defaults
    bool defaults_hidden_{false};
    // A `@[track_caller]` body's caller location, which `@src()` and the test builtins report
    stdx::option<operand> caller_location_{};
    // What `@setRuntimeSafety` set in each body being analyzed, innermost last
    std::vector<stdx::option<bool>> safety_scopes_;
    // How many `{}` blocks enclose the code being analyzed, which `@setEval*Limit` may scope over
    usize block_depth_{0};
    // The known values of temporaries built at runtime, which only vector folds read
    ankerl::unordered_dense::map<usize, built_temp> built_values_;
    // The segment each call returning a runtime reference ended in
    ankerl::unordered_dense::map<inst_id, gir::segment_id> reference_segments_;
    // Calls an `if` tests, which fold when they can run at compile time
    ankerl::unordered_dense::set<inst_id> tested_calls_;
    ankerl::unordered_dense::set<inst_id> comptime_tests_;
    // Declaration uses a module initializer addresses, and whether the address is `mut`
    ankerl::unordered_dense::map<inst_id, bool> addressed_decls_;
    // The `dyn` call whose arguments start at each instruction, and the entries loaded for them
    ankerl::unordered_dense::map<inst_id, inst_id>   dyn_receivers_;
    ankerl::unordered_dense::map<inst_id, dyn_entry> dyn_entries_;
    // The reference each binary operator read its left side through
    ankerl::unordered_dense::map<inst_id, gir::value> reference_reads_;
    // A binary operator's left side read through a returned reference right after its call
    ankerl::unordered_dense::map<inst_id, std::pair<gir::value, operand>> early_reads_;
    // Known aggregates a runtime body addresses, each built once in the entry (entry_aggregate)
    ankerl::unordered_dense::map<ip::index, place> entry_built_;
    // Compile-time string parameters built on entry, which spilling them reuses
    ankerl::unordered_dense::map<inst_id, gir::value> entry_strings_;
    // The global a compile-time `T.member` or `*p` read folded to its value, which `^` names
    ankerl::unordered_dense::map<inst_id, std::string_view> addressed_globals_;
    // Local `const` whose initializer is folding (rewritten to `let` by a fix).
    stdx::option<inst_id> folding_local_;
    // Frame `folding_local_` is folded in, comptime callees do not share it.
    u32 folding_frame_{0};
    // The packed fields a nested packed field's place is reached through
    std::vector<place> packed_parents_;
    // The pattern each opaque pattern node was built from, by its AST node
    ankerl::unordered_dense::map<usize, inst_id> opaque_patterns_;
    // Whether the match being built reaches its scrutinee through a reference, mutable or not,
    // which a top-level `&` pattern names
    stdx::option<bool> scrutinee_through_ref_;
    // How many references or pointers the pattern being built is reached through
    u32 deref_depth_{0};
    // The instruction last analyzed, which an error with no source of its own points at
    stdx::option<source> last_src_;
    // Nonzero inside a comptime body of a runtime function, where nothing may emit GIR
    usize comptime_depth_{0};
    // Inside a signature's `@TypeOf`, which reads a runtime parameter's type only
    bool only_types_{false};
    // A signature with a runtime parameter bound, whose `@TypeOf` operands run in a scratch body
    bool binds_runtime_{false};
    // Inside an operand that is never run, like `@TypeOf`'s, which copies nothing
    bool unevaluated_{false};
    // The rounded values each float match's arms have taken so far, innermost match last
    std::vector<ankerl::unordered_dense::set<ip::index>> float_arms_;
    // The values `capture` instructions read, and the type whose namespace holds the body
    std::vector<ip::index> captures_;
    std::vector<u32>       pack_captures_;
    // A closure body's captures read from its environment, by capture slot
    std::vector<stdx::option<operand>> env_values_;
    // The environment the next call of a local generic's instance takes first
    stdx::option<gir::value> call_env_;
    // Whether the next call's first argument is a method's receiver, which the call didn't list
    bool receiver_first_{false};
    // Binds a generic's runtime parameters to their declared types, without arguments
    bool placeholder_args_{false};
    // Whether the generic call binding its arguments has a receiver first
    bool binding_receiver_{false};
    // The frame whose compile-time memory a compile-time closure's body may store to
    stdx::option<u32> env_frame_;
    // The call instruction being analyzed, and the function each call reached
    stdx::option<inst_id>                                           calling_;
    ankerl::unordered_dense::map<inst_id, gsl::not_null<instance*>> callees_;
    // Whether a `move` is reading its operand, which may take a pinned value out of its place
    bool moving_{false};
    // Instructions a runtime path ends at, such as a call that never returns
    ankerl::unordered_dense::set<inst_id> path_ends_;
    // Each call paired with an argument it borrows rather than copies
    ankerl::unordered_dense::set<u64> borrowed_args_;
    // How each method call takes the object it is called on
    ankerl::unordered_dense::map<inst_id, ast::type_modifier::modifier> receiver_uses_;
    // The `dyn` calls whose interface method is `@[discardable]`
    ankerl::unordered_dense::set<inst_id> discardable_calls_;
    // References to `@[testing]` functions by name, and the callee a call is resolving
    ankerl::unordered_dense::map<inst_id, std::string> testing_refs_;
    stdx::option<inst_id>                              resolving_callee_;
    // Analyzing the subject a test names, which may be a `@[testing]` function
    bool naming_test_subject_{false};
    // What a module-level `const` yields, which may alias a `@[testing]` function
    stdx::option<inst_id>        aliased_;
    stdx::option<nominal&>       scope_;
    stdx::option<sema::type&>    self_type_;
    stdx::option<impl_instance&> impl_;
    std::string                  symbol_prefix_;
    // The declared function's body waits for a use, as a parameterized impl's methods do
    bool on_use_{false};
    u32  frame_;
    u32  runtime_depth_{0};
    // The arms being analyzed that a known condition skips
    u32                untaken_{0};
    u32                alloc_base_;
    stdx::option<jump> jump_;
    // Per comptime block left by a `break` before its last statement, that `break`
    ankerl::unordered_dense::map<inst_id, inst_id> early_breaks_;
    // This body's number among the analyses that type expressions for the index
    stdx::option<u32> index_pass_;

    friend class definedness;
};

} // namespace ghoti::sema::analysis
