#pragma once

#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/id.hh"
#include "gir/instruction.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

enum class decl_status : u8 {
    UNRESOLVED,
    IN_PROGRESS,
    RESOLVED,
    FAILED,
};

struct impl_instance;

// A type a `where` or `impl` bound names, and the interface it says that type has
struct held_bound {
    gsl::not_null<types::type*> subject;
    gsl::not_null<types::type*> iface;
    // The interface as a `where` clause wrote it, empty where no clause did
    gsl::span<const inst_id> written{};
};

// The bounds one declaration's body may count on, and those of what encloses it
struct bound_scope {
    std::vector<held_bound>          bounds;
    stdx::option<const bound_scope&> outer{};
};

struct decl_state {
    decl_status           status{decl_status::UNRESOLVED};
    stdx::option<operand> value{};
    // Whether its value was given a GIR global
    bool has_storage{false};
};

// How an instance binds one of its template's parameters
struct param_binding {
    // The comptime value it is bound to, none for a runtime parameter
    stdx::option<ip::index> value;
    // Whether it has a GIR parameter, which a type parameter keeps though its value is known
    bool has_slot;
    // A pack's GIR parameters, one per value it holds
    stdx::option<usize> pack_size{};
    // A `comptime` pack's values, which take no GIR parameters
    std::vector<ip::index> pack_values{};
};

// A closure's environment, and the field each capture slot reads
struct closure_env {
    gsl::not_null<types::type*>    type;
    std::vector<stdx::option<u32>> fields;
    // A captured pack's slot and its length, its elements the fields from the slot's on
    std::vector<std::pair<u32, u32>> pack_slots{};
    // The environment parameter's name, and the capture slot naming the function itself
    std::string_view  self_name{"self"};
    stdx::option<u32> self_slot{};
    // A local generic's binding type, a function type holding this environment
    stdx::option<types::type&> value_type{};
    // The number a generic value's type is spelled with in a monomorph's symbol
    u32 id{0};
};

struct instance;

// The call that first made a generic's instance, and the body it is in
struct instance_use {
    gsl::not_null<const unit*>    u;
    source                        src;
    stdx::option<const instance&> by{};
    // The instance type whose field or member made the call, where no function's body did
    stdx::option<const nominal&> within{};
};

// What calling a function with a frame makes: a generator, a future, or an async generator's stream
enum class frame_kind : u8 {
    GEN,    // `gen fn`
    ASYNC,  // `async fn`
    STREAM, // `async gen fn`
};

// The keywords before `fn` that make a frame of `kind`
[[nodiscard]] constexpr auto keywords_of(frame_kind kind) noexcept -> std::string_view {
    switch (kind) {
    case frame_kind::GEN:    return "gen";
    case frame_kind::ASYNC:  return "async";
    case frame_kind::STREAM: return "async gen";
    }
    return "gen";
}

// A `gen fn`, `async fn` or `async gen fn` instance's frame, and what its body yields or returns
struct generator_info {
    gsl::not_null<types::type*> yields; // what a `gen fn` yields, or an `async fn`'s output
    // What each resume gives: `Option(yields)`, or `Poll(Option(yields))` with a context
    gsl::not_null<types::type*> resumed;
    gsl::not_null<types::type*> frame;
    // `builtin.Generator(frame, yields)` or `builtin.AsyncFrame(frame, yields)`, what a call gives
    gsl::not_null<types::type*> type;
    // An `async fn`'s `&mut builtin.Context`, which each poll passes its body
    stdx::option<types::type&> context{};
    // The split body's function, which `@resume` calls
    std::string resume_symbol{};
    // Its body failed, which already reported why
    bool       failed{false};
    frame_kind kind{frame_kind::GEN};
    // Its body drops its parameters when it is cancelled before its first step
    bool drops_at_start{false};
    // The function whose body its frame runs
    stdx::option<instance&> body{};
    // A closure over compile-time memory makes it, so no program ever resumes one
    bool only_comptime{false};
};

// An interface's method as a call through `dyn` or a bound sees it, `self`'s type first
struct required_call {
    gsl::not_null<const unit*>                     owner;
    inst_id                                        func;
    std::vector<gsl::not_null<const types::type*>> params;
    gsl::not_null<const types::type*>              result;
    gsl::not_null<const types::type*>              self_type;
};

// What a function written in a body gives back, or keeps, of what its parameters borrow
struct body_borrows {
    // Whether the regions here are those of the signature that tells alike type arguments apart
    bool apart{false};
    // Whether a frame of it that is dropped uses what it held as it was last suspended
    bool cancels_with_held{false};
    // The parameters that lend a generator or a future it may start, by a bit for each
    u64 starts{0};
    // Those that are a generator or a future it only gives to what lets go of it
    u64 ends{0};

    // Each borrow of a capture, by its slot, that it puts into another capture
    struct moving {
        u32 from;
        u32 slot;
        u32 into;
        // Whether it is of something inside what that borrow lends, and that was changed since
        bool behind{false};
        bool stale{false};

        [[nodiscard]] auto operator==(const moving&) const noexcept -> bool = default;
    };

    // What another thread may still be using as it returns
    struct lending {
        bool of_capture; // whether `index` is a capture's slot, or a parameter and its slot
        u32  index;
        bool may_write;
        // Whether the thread lasts only as long as a parameter does, as a scope's do
        bool by_param;

        [[nodiscard]] auto operator==(const lending&) const noexcept -> bool = default;
    };

    // A borrow that a parameter only holds, by the parameter and its slot, and where it is used
    struct held {
        u32     param;
        u32     slot;
        inst_id at;
        // Whether it is freed only where what the function gives is no failure
        bool on_success{true};
        // Whether something else is stored where it was held on every way out that freed it
        bool replaced{true};
        // The field of the parameter that the borrow is in, where one alone does it
        stdx::option<std::vector<std::string_view>> field{};
    };

    // Something inside what a borrow lends, that a slot of the result or of a parameter is given
    struct leading {
        // The slot of what a frame holds past where it was suspended, not of what it gives
        static constexpr u32 IN_FRAME{std::numeric_limits<u32>::max()};

        bool                of_capture;            // whether `from` is a capture, not a parameter
        std::pair<u32, u32> from;                  // which one, and the slot of its borrow
        stdx::option<std::pair<u32, u32>> into;    // the parameter and its slot, or the result
        u32                               slot{0}; // which slot of the result
        // The field of the parameter it is stored in, where nothing but fields leads there
        stdx::option<std::vector<std::string_view>> field{};

        [[nodiscard]] auto operator==(const leading&) const noexcept -> bool = default;
    };

    struct refilling {
        u32                                        param;
        stdx::option<u32>                          slot; // the borrow changed by, or none at all
        bool                                       on_success;
        std::vector<std::vector<std::string_view>> fields;
    };

    struct reading {
        u32                           param;
        stdx::option<u32>             slot;
        std::vector<std::string_view> field;

        [[nodiscard]] auto operator==(const reading&) const noexcept -> bool = default;
    };

    // A field of what a parameter lends, by the parameter
    using lent_field = std::pair<u32, std::vector<std::string_view>>;

    // That what is somewhere in one field of a parameter may be in another from then on
    struct shuffling {
        // Marks a capture instead, by its slot
        static constexpr u32 CAPTURED{1U << 31U};

        u32                           param;
        std::vector<std::string_view> from;
        std::vector<std::string_view> to;

        [[nodiscard]] auto operator==(const shuffling&) const noexcept -> bool = default;
    };

    // A field of what a parameter's borrow leads to, by the parameter and the slot of the borrow
    struct lent_part {
        u32                           param;
        u32                           slot;
        std::vector<std::string_view> field{};

        [[nodiscard]] auto operator<=>(const lent_part&) const = default;
    };

    // What is read by one borrow after a change by another
    struct crossing {
        lent_part read;
        lent_part changed;

        [[nodiscard]] auto operator==(const crossing&) const noexcept -> bool = default;
    };

    // That a parameter was a success or `true`, or else the reverse, where the result is `where`
    struct telling {
        u32  param;
        bool held;
        bool where;

        [[nodiscard]] auto operator==(const telling&) const noexcept -> bool = default;
    };

    // For each slot of the result, the regions of the signature it was given
    std::vector<std::vector<u32>> returned;
    // The slots of the result that borrow what a closure captured by value
    std::vector<u32> of_captures;
    // The captures it writes to, and the region of what each may keep
    std::vector<std::pair<u32, u32>> kept;
    std::vector<moving>              moved;
    // The captures whose contents it may move, each with the slot it goes through
    std::vector<std::pair<u32, u32>> ended;
    // Those whose memory it frees, and those that have to be `'static`
    std::vector<u32>     freed;
    std::vector<u32>     lasting;
    std::vector<lending> lent;
    // The mutable globals whose contents it may move or release, by symbol
    std::vector<std::string_view> globals;
    // Those by which it may move or release what they lead to, and those whose memory it frees
    std::vector<held>    changed;
    std::vector<held>    released;
    std::vector<leading> leads;
    // The fields that hold nothing from before their memory changed, on one kind of exit
    std::vector<refilling> refilled;
    // A field read while it may be as it was, and the borrow its memory was changed by before that
    std::vector<reading> reads;
    // Those left holding what the body then changed, and those given what another field held
    std::vector<lent_field> stale;
    std::vector<shuffling>  shuffled;
    std::vector<crossing>   crossings;
    // The parameters that lend one of their borrows to where another of them was
    std::vector<u32>     mixed;
    std::vector<telling> told;
    // Those whose contents it may move or release with no mark, as an impl for many types may
    std::vector<u32> unmarked;
};

// What a body calls and which globals it names, for what another thread may reach through it
struct body_reach {
    struct call {
        gsl::not_null<instance*> to;
        source                   at;
    };

    struct global {
        std::string_view            symbol;
        gsl::not_null<types::type*> type;
        bool                        is_mutable; // whether it is declared `let mut`
        source                      at;
        // Whether it is given another value or handed out by `&mut`, past whatever guards it
        bool overwritten{false};
    };

    std::vector<call>   calls;
    std::vector<global> globals;
};

// An argument that an `impl Fn<'s>(x: &'s T)` lends for each call alone, by the slots that do
struct lent_argument {
    usize            place;
    std::vector<u32> slots;
};

// A function given to a parameter that lends some of its own arguments for one call at a time
struct given_function {
    gsl::not_null<const unit*>     owner;
    source                         at;
    gsl::not_null<const instance*> given;
    std::vector<lent_argument>     lent;    // the arguments it may keep no borrow of
    std::vector<lent_argument>     outside; // those among them that no result may borrow either
};

struct instance;

// A call that leaves defaults off, by the function and how many of its parameters it gives
struct default_fill {
    // None for a `dyn`'s method, which only its vtable knows
    stdx::option<instance&> target{};
    usize                   given;
    // Whether the default of each one left off borrows what it made, once its body is analyzed
    std::vector<bool> borrows_own{};
    // The method called through a `dyn`
    std::string_view method{};
};

// The first item of a `where` clause an analysis doesn't satisfy
struct where_failure {
    usize index;
    // As a message names it: `'f32: builtin.Comparable'`, or "its `where` condition"
    std::string item;
    // Where the clause writes the item
    uir::source at;
    // What the subject implements of what the item requires, when it has part of it
    stdx::option<std::string> close{};
    // The type that didn't implement the bound, for a `Type: Interface` item
    stdx::option<types::type&> subject{};
    // What a condition's own `@compileError` says instead
    stdx::option<std::string> says{};
};

// A function's signature, and the GIR function its body is analyzed into
struct instance {
    gsl::not_null<const unit*>  owner;
    decl_id                     decl;
    inst_id                     func;
    std::string                 symbol;
    gsl::not_null<types::type*> type;
    // The GIR parameters' types
    std::vector<gsl::not_null<types::type*>> params;
    gsl::not_null<types::type*>              return_type;
    gir::linkage                             linkage{gir::linkage::INTERNAL};
    bool                                     weak{false};
    bool                                     queued{false};
    // Returns `type`, so every call runs at compile time and there is no runtime body
    bool comptime_only{false};
    // One per UIR parameter of a generic's instance, empty for a non-generic function
    std::vector<param_binding> bindings{};
    // The return type is `auto` until the body's first `return` fixes it
    bool        infers_return{false};
    bool        analyzed{false};
    std::string source_name{};
    // The name a function written in a body is bound to, which a call of it is reported by
    std::string_view local_name{};
    // The values the body's `capture`s read, and which of them hold a pack as an array
    std::vector<ip::index> captures{};
    std::vector<u32>       pack_captures{};
    // The type a member function's `self` has, before its modifier
    stdx::option<types::type&> self_type{};
    // The `self` parameter's modifier, for a method
    stdx::option<ast::type_modifier::modifier> self_modifier{};
    // The type whose namespace declares the function
    stdx::option<nominal&> scope{};
    // The applied impl declaring a method, whose sibling members its body reads
    stdx::option<impl_instance&> impl{};
    // The bounds its body takes methods from
    stdx::option<const bound_scope&> bounds{};
    // Its folded attributes, once known
    stdx::option<sema::resolved_attributes> attributes{};
    // A closure's body takes its environment first
    stdx::option<closure_env&> env{};
    // A compile-time closure's borrowed places by capture slot, and the frame that made them
    std::vector<stdx::option<operand>> comptime_env{};
    stdx::option<u32>                  env_frame{};
    // The capture slot of a local function's own name
    stdx::option<u32> self_capture{};
    // The local generic an instance's own name reads as, rather than the instance
    stdx::option<generic_fn&> self_generic{};
    // The generic it is an instance of
    stdx::option<generic_fn&> from_generic{};
    // Packs captured only for their length, by slot, as `undefined` values of their types
    std::vector<std::pair<u32, std::vector<ip::index>>> known_packs{};
    // A `test` block's body, which may call `@[testing]` functions
    bool is_test{false};
    // Where a generic's instance was first called, which its errors point back to
    stdx::option<instance_use> made_at{};
    // The same for a method of an instance type, which comes with the type
    stdx::option<instance_use> called_at{};
    // How many instances made one another on the way to this one
    usize made_depth{0};
    // Whether going past the recursion limit to make this instance was reported
    bool depth_reported{false};
    // A frozen analysis made it, so an analysis layered over that one must not write it
    bool sealed{false};
    // A `gen fn`'s, whose call makes its frame
    stdx::option<generator_info&> generator{};
    // What a function made for the calls that leave defaults off calls
    stdx::option<instance&> wraps{};
    // What it runs defaults for, when it is made for the calls that leave some off
    stdx::option<default_fill> fills{};
    // What of its `where` clause its type doesn't meet, which every use of the method reports
    stdx::option<where_failure> unmet{};
    // Written in a body, so its own body can say what its signature leaves out
    bool is_literal{false};
    // What its body reaches, once it is checked
    stdx::option<body_reach> reach{};
    // What the body of such a one was found to do with what its parameters borrow
    stdx::option<body_borrows> borrows{};

    // One the linker finds, which no function literal of its module declares
    [[nodiscard]] auto is_extern() const noexcept -> bool {
        return linkage == gir::linkage::EXTERN;
    }

    // The first call that led to it, which what is wrong with this instance alone points back to
    [[nodiscard]] auto asked_by() const noexcept -> stdx::option<const instance_use&> {
        if (made_at) { return *made_at; }
        return called_at ? stdx::option<const instance_use&>{*called_at} : stdx::none;
    }
};

// A call of a body that wasn't known in full yet, kept to go by what that is found to do
struct crossing_call {
    // Where a borrow that the call was given leads, by the parameter and the slot it is given for
    struct place {
        u32                           param;
        u32                           slot;
        inst_id                       root;
        std::vector<std::string_view> path;
        std::string                   name;
        // The part of what the caller was lent that it is in, and whether it is all of that
        stdx::option<body_borrows::lent_part> part{};
        bool                                  whole{false};
    };

    stdx::option<instance&>        caller; // none for a `test`
    gsl::not_null<const instance*> called;
    gsl::not_null<const unit*>     u;
    source                         src;
    std::vector<place>             given;
    // How many of the crossings found in `called` the caller already has
    usize seen{0};
};

// One `@[...]` entry with the operands of its arguments
struct attribute_item {
    ast::attribute_kind kind;
    std::vector<ref>    args;
    source              src;
    inst_id             inst;
};

// One field of a reflection struct being built
struct info_field {
    std::string_view name;
    ip::index        value;
};

// What an attribute list annotates
struct attribute_site {
    ast::attribute_target     target;
    bool                      returns_void{false};
    stdx::option<const decl&> declared_by{};
};

// How a generic's instances have made one another
struct generic_growth {
    // Its instances chained past the recursion limit, or made too many of one another
    bool runaway{false};
    // How many of its instances were made by one of its own instances
    usize self_made{0};
};

// A function declaration with comptime, `auto` or `type` parameters
struct generic_fn {
    gsl::not_null<const unit*>   owner;
    decl_id                      decl;
    inst_id                      func;
    std::string                  name;
    bool                         weak{false};
    std::vector<ip::index>       captures{};
    std::vector<u32>             pack_captures{};
    stdx::option<types::type&>   self_type{};
    stdx::option<nominal&>       scope{};
    stdx::option<impl_instance&> impl{};
    // The bounds in force where it's declared, which its instances add their own to
    stdx::option<const bound_scope&> bounds{};
    // The ctor instance declaring it, which its instances' symbols end with
    stdx::option<types::type&> enclosing{};
    // A local generic's captures, which every instance takes first
    stdx::option<closure_env&> env{};
    // What its instances' symbols end with, for a local generic of a generic's instance
    std::string suffix{};
    // A compile-time closure's borrowed places, which its instances share
    std::vector<stdx::option<operand>> comptime_env{};
    stdx::option<u32>                  env_frame{};
    // The type its value has, holding its environment when it captures, and its number there
    stdx::option<types::type&> value_type{};
    u32                        value_id{0};
    // The attributes no parameter decides, once `@typeInfo` asks
    stdx::option<sema::resolved_attributes> attributes{};
    // The capture slot of a local generic's own name, which its instances read as the generic
    stdx::option<u32> self_capture{};
    // A local generic's binding, which its instances are reported by
    std::string_view local_name{};
    // How far its instances have run into one another
    generic_growth growth{};
    // `I.f` used as a value: each call or signature takes the `f` of its receiver's impl of `I`
    stdx::option<types::type&> dispatch{};
    std::string_view           dispatch_name{};
    // A frozen analysis made it, so an analysis layered over that one must not write it
    bool sealed{false};
};

// What a function declared inside a type sees of it
struct member_context {
    std::vector<ip::index> captures{};
    // The captures holding a pack, as an array of its values
    std::vector<u32> pack_captures{};
    // The capture slot of a literal's own name, which it calls itself by
    stdx::option<u32>          self_capture{};
    stdx::option<types::type&> self_type{};
    // The prefix a ctor instance's members are named under: `Box__u8`
    std::string_view       symbol_prefix{};
    stdx::option<nominal&> scope{};
    // The impl applied whose members a body reads, as a method reads a sibling `const`
    stdx::option<impl_instance&> impl{};
    // The bounds in force where it's declared
    stdx::option<const bound_scope&> bounds{};
    // The whole symbol, for a function no declaration names: an interface's default method
    std::string_view symbol{};
    // A body analyzed only once something uses it, like a parameterized impl's methods
    bool on_use{false};
};

// A capture a compile-time function value folds in
struct named_capture {
    std::string_view name;
    ip::index        value;
};

// A function literal a runtime body declares
struct local_decl {
    inst_id                                             inst;
    inst_id                                             func;
    member_context                                      member;
    std::string_view                                    name{};
    std::vector<types::closure_capture>                 env_captures{};
    std::vector<stdx::option<u32>>                      fields{};
    std::vector<std::pair<u32, u32>>                    pack_slots{};
    stdx::option<u32>                                   self_slot{};
    std::vector<std::pair<u32, std::vector<ip::index>>> known_packs{};
    // A capturing generic's type as written, for its environment
    stdx::option<types::type&> signature{};
};

// A function literal a runtime body declares, by its instruction, enclosing function and captures
struct local_fn {
    u32                            unit_index;
    inst_id                        inst;
    gsl::not_null<const instance*> enclosing;
    std::vector<ip::index>         captures;
    operand                        fn;
};

// A generic function and every parameter's interned binding: a value, or a runtime type
struct instance_key {
    gsl::not_null<const generic_fn*> fn;
    std::vector<ip::index>           args;

    [[nodiscard]] auto operator==(const instance_key&) const noexcept -> bool = default;
};

struct instance_key_hash {
    using is_avalanching = void;
    [[nodiscard]] auto operator()(const instance_key& key) const noexcept -> u64;
};

// An argument of a generic call, with the instruction that computed it when it has one
struct call_arg {
    operand           value;
    stdx::option<ref> written{};
    // Whether the call leaves it off, so that it is its parameter's default
    bool left_off{false};
};

// A call of a generic that left out the leading arguments its result type gives
struct waiting_call {
    gsl::not_null<generic_fn*> g;
    inst_id                    inst;
    std::vector<call_arg>      args;
    // How many it left out, and how many of `args` come before them
    usize leading;
    usize self{0};
    // How many of those are the leading arguments it does write
    usize                    first{0};
    source                   src;
    source                   callee_src;
    stdx::option<gir::value> env{};
    // Whether the first argument is the receiver, which the call didn't list
    bool receiver{false};
    // Whether it was reached at compile time, where it is then made too
    bool comptime{false};
    // How a `@call` asked for it to be made
    stdx::option<ast::call_modifier> how{};
    // The mutability of the object a `mut?` method was called on, which its result takes
    stdx::option<types::mut::mutability_modifiers> receiver_mut{};
    // What it gave once it was made, for one type and at compile time or not
    struct outcome {
        gsl::not_null<const types::type*> type;
        bool                              comptime;
        operand                           value;
    };
    stdx::option<outcome> made{};
};

// What a generic returns for parameters that stand for any type or value
struct result_shape {
    stdx::option<types::type&> type{};
    // The stand-in or unknown value of each leading `comptime` parameter that `type` gives
    std::vector<ip::index> params{};
    // How many of `params` the type gives, where the ones it doesn't have defaults
    usize given{0};
};

// An `impl` bound on one of a function's parameters
struct impl_bound {
    u32              param;
    std::vector<ref> interfaces;
};

// A generic call's arguments bound to its template's parameters
struct generic_binding {
    instance_key                             key;
    std::vector<param_binding>               bindings{};
    std::vector<gsl::not_null<types::type*>> slots{};
    std::vector<std::string>                 mangled_params{};
    std::vector<std::string>                 comptime_suffixes{};
    stdx::option<types::type&>               return_type{};
    // What its `where` clause and `impl` parameters say of these arguments
    std::vector<held_bound>                    bounds{};
    bool                                       infers_return{false};
    stdx::option<ast::type_modifier::modifier> self_modifier{};
    // Arguments an `impl Fn` parameter picked a method for, by position
    std::vector<std::pair<usize, operand>> picked{};
};

// How a generic is called once its arguments are bound
struct bound_call {
    const source&                   src;
    const stdx::option<gir::value>& env;
    // How many arguments were given before its defaults filled the rest in
    usize listed_first;
    // Whether a helper runs those defaults
    bool runs;
    // Whether the first argument is the receiver, which the call didn't list
    bool receiver;
};

// How many compile-time frames one analysis may make by default
inline constexpr usize DEFAULT_FRAME_LIMIT{1'024};

// Which quota a `@setEval*Limit` sets
enum class eval_limit : u8 {
    RECURSION,
    UNROLL,
    FRAMES,
};

// The quotas every compile-time loop and call is bounded by
struct eval_limits {
    usize recursion;
    usize unroll;
    // How many compile-time instructions one analysis may run, unbounded when none
    stdx::option<u64> steps{};
    // How many bytes `@comptimeAlloc` blocks not yet freed may hold, unbounded when none
    stdx::option<u64> heap_bytes{};
    // How many compile-time frames one analysis may make
    usize frames{DEFAULT_FRAME_LIMIT};
};

} // namespace ghoti::sema::analysis
