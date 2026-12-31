#pragma once

#include <string>
#include <utility>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

// One place in a type that borrows, in the order the type is read
struct region_slot {
    enum class kind : u8 {
        BORROW,   // a reference's or a slice's own
        DECLARED, // a region its type declares
        UNNAMED,  // what a type borrows in fields that name no region
        ERASED,   // what a `dyn Fn`, a frame or a stand-in holds, all of it together
        OBJECT,   // what a trait object holds, which nothing is written to
        ORIGIN,   // where the memory a value owns came from
    };

    kind what;
    // Whether it is a `&mut`, a `mut?` or a `[]mut`, as all of an UNNAMED one's are
    bool is_mutable{false};
    // How many of the slots after a BORROW are those of what it borrows
    u32 reaches{0};
    // Whether memory is taken from it, as a DECLARED one of an `@[allocator]` type's is
    bool allocates{false};
    // Whether its type only says it borrows, as a handle or one that holds a raw pointer does
    bool is_phantom{false};
    // Whether it is written through, by itself or by any field
    bool writes{false};

    [[nodiscard]] auto operator==(const region_slot&) const noexcept -> bool = default;
};

// What a type borrows in fields that name no region, the most telling last
enum class hidden_borrow : u8 {
    NONE,
    MUTABLE, // only through `&mut` and `[]mut`
    ANY,
};

// The type parameter that something was given for, and the constructor, function or impl it is of
struct type_origin {
    u32     unit;
    inst_id maker;
    inst_id param;

    [[nodiscard]] auto operator==(const type_origin&) const noexcept -> bool = default;
};

// What a written type says about one of its slots
struct region_term {
    enum class kind : u8 {
        UNWRITTEN, // left to the default rule
        STATIC,
        SELF,     // the memory of the value whose field it is
        DECLARED, // `index` of the list `scope` of `owner`
        HELD,     // slot `index` of the type parameter bound to `type`
        HIDDEN,   // what a value of `type` borrows without naming it
        ORIGIN,   // where the memory that a value of `type` owns came from
        LOST,     // slot `index` of `type`, computed in a way that says nothing of its regions
    };

    kind                             what{kind::UNWRITTEN};
    u32                              index{0};
    stdx::option<const unit&>        owner{};
    uir::region_scope_id             scope{};
    stdx::option<const types::type&> type{};
    // The type or `self` that could name an UNWRITTEN one, or the `@TypeOf(...)` of a LOST one
    stdx::option<inst_id> at{};
    // Whether it stands for fields that name no region, which a signature can't name either
    bool unnamed{false};
    // Whether its type declares others too, which naming this one alone would leave out
    bool partial{false};
    // Whether it is the region of the borrow before it, as a trait object's is unless it says
    bool follows{false};
    // Whether it is a name from around the declaration, as an interface's associated type is
    bool outer{false};

    // The parameter whose slot it is, where its own type says no more than that
    stdx::option<inst_id> param{};
    u32                   param_slot{0};
    // Which type parameter a HELD one is of, as two may be bound to one type
    stdx::option<type_origin> origin{};

    // Whether both stand for one region, which two unwritten ones never do
    [[nodiscard]] auto same_region(const region_term& other) const noexcept -> bool;
};

// A signature with a number for each region in it: slots with the same one share it
struct signature_regions {
    struct parameter {
        inst_id                          inst;
        stdx::option<const types::type&> type{}; // none for a pack
        std::vector<region_slot>         slots{};
        std::vector<u32>                 regions{}; // one per slot
        // Whether a call ends what was borrowed from inside the argument
        bool ends_contents{false};
        // Whether it may do so by writing, which reaches what the argument borrows to write too
        bool invalidates{false};
        // Whether it ends it only where the call succeeds
        bool on_success{false};

        auto mark(u32 bit, bool only_on_success = false) -> void {
            on_success    = only_on_success && (on_success || !ends_contents);
            ends_contents = true;
            invalidates   = invalidates || bit == uir::flags::PARAM_INVALIDATES;
        }
    };

    // By UIR parameter, `self` first
    std::vector<parameter> params;
    // Whether it gives regions of their own to type parameters that are bound to one type
    bool                     is_apart{false};
    std::vector<region_slot> result_slots;
    // The type of its result, or of the frame it makes
    stdx::option<const types::type&> result_type{};
    // What the signature says of each of the result's slots, and what each may borrow from
    std::vector<region_term>      result_terms;
    std::vector<std::vector<u32>> result;
    // What each region is, for messages
    std::vector<region_term> regions;
    // For each region, those it is declared to outlive, through others too
    std::vector<std::vector<u32>> outlives;
    // Each `where 'f: 'ev`, by which what `'f` borrows stays as long as what `'ev` does
    std::vector<std::pair<u32, u32>> kept;
    // Whether it puts what it is given into `self`, even by `&self`, by `where T: 'self`
    bool stores_in_self{false};
    // Whether what it gives never overlaps, by `@[disjoint]`
    bool is_disjoint{false};

    // Whether what lives in `longer` may go where `shorter` is wanted
    [[nodiscard]] auto flows(u32 longer, u32 shorter) const -> bool;
};

// A signature as it is written, and the types it turned out to have
struct written_signature {
    gsl::not_null<const unit*>                     owner;
    inst_id                                        func;
    std::vector<gsl::not_null<const types::type*>> params;
    gsl::not_null<const types::type*>              result;
    // Whether the body decides what the result is
    bool infers{false};
    // What the frame a generator or an `async fn` makes gives, which its signature writes
    stdx::option<const types::type&> output{};
    stdx::option<const nominal&>     self{};
    stdx::option<const types::type&> self_type{};
    // The impl around a method, whose own regions name its target's
    stdx::option<const impl_instance&> impl{};
    gsl::span<const param_binding>     bindings{};
    // What its `where` clause says of its types, and of those around it
    stdx::option<const bound_scope&> bounds{};
    // The values the names it takes from around it stand for
    gsl::span<const ip::index> captures{};
    // Its declaration, whose names those of a type or an impl around it are
    stdx::option<decl_id> decl{};
    // Whether it is an interface's, whose associated types stand for ones that aren't known
    bool required{false};
    // Whether what it gives as `@This()` may borrow what it was given, as an impl's type decides
    bool any_self{false};
    // Whether type parameters bound to one type have regions of their own
    bool apart{false};
};

// A parameter an impl's method borrows from for longer than the interface's says
struct region_misfit {
    usize          param;
    stdx::opt_size kept_by; // none when it is the result that borrows it
};

// Which regions types and signatures hold, kept beside the types, which never have any themselves
class region_slots {
  public:
    explicit region_slots(compilation& c) noexcept : c_{c} {}

    // Where `t` borrows, outermost first
    [[nodiscard]] auto slots_of(const types::type& t) -> std::vector<region_slot>;
    [[nodiscard]] auto slot_count(const types::type& t) -> usize;
    // Slot `index` of `t`, then the same one as a slot of each part of `t` it lies in
    [[nodiscard]] auto parts_holding(const types::type& t, usize index)
        -> std::vector<std::pair<gsl::not_null<const types::type*>, usize>>;
    // Whether what slot `index` of `t` borrows is a whole `reached`, as its fields say
    [[nodiscard]] auto refers_to(const types::type& t, usize index, const types::type& reached)
        -> bool;
    // Where the type of `n`'s field `field` is written, empty for one that is computed
    [[nodiscard]] static auto field_body(const nominal& n, usize field)
        -> stdx::option<gsl::span<const inst_id>>;
    // What the declaration of `n`'s field `field` says of each slot of the field's type
    [[nodiscard]] auto field_terms(const nominal& n, usize field) -> std::vector<region_term>;
    // What each slot of `n` is, in the words of its own declaration
    [[nodiscard]] auto own_terms(const nominal& n) -> std::vector<region_term>;
    // Where in `u` the type that left `term` unwritten may name its region
    [[nodiscard]] static auto site_of(const unit& u, const region_term& term)
        -> stdx::option<sema::region_site>;
    // A name for `inst`'s list that no list around it or inside it has, `first` when it is free
    [[nodiscard]] static auto fresh_region(const unit& u, inst_id inst, std::string_view first)
        -> std::string;
    // Warns of each field of `n` that borrows and doesn't say from what
    auto check_fields(const nominal& n) -> void;
    // How many slots of `n` come before those of its arguments
    [[nodiscard]] auto own_count(const nominal& n) -> usize;
    // The slots of `n` whose regions the one at `slot` outlives, by a `where T: 'a` of its own
    [[nodiscard]] auto outlived_in(const nominal& n, usize slot) -> std::vector<usize>;
    // The types that the constructor of `n` was given, whose slots come after `n`'s own
    [[nodiscard]] auto type_arguments(const nominal& n)
        -> std::vector<gsl::not_null<const types::type*>>;
    // Whether memory is taken from a value of `n`, by `@[allocator]`
    [[nodiscard]] static auto is_allocator(const nominal& n) -> bool;
    // How many regions `n` declares, before what its type arguments hold
    [[nodiscard]] static auto declared_count(const nominal& n) -> usize;
    // The list declaring them, which a type constructor may hold for the struct it returns
    [[nodiscard]] static auto scope_of(const nominal& n) -> stdx::option<uir::region_scope_id>;
    [[nodiscard]] auto signature_of(const instance& fn, bool apart = false) -> signature_regions;
    [[nodiscard]] auto signature_of(const written_signature& fn) -> signature_regions;
    // Which arguments of `fn`'s `param`, an `impl Fn<'s>(x: &'s T)`, are lent for each call alone
    // where `takes` are the parameters of the function that it was given
    [[nodiscard]] auto lent_per_call(const instance&                                    fn,
                                     inst_id                                            param,
                                     gsl::span<const gsl::not_null<const types::type*>> takes,
                                     bool named_only) -> std::vector<lent_argument>;
    // Keeps `given` until its body is known, which `check_given_functions` then goes by
    auto check_later(given_function given) -> void;
    // Warns of each function that lets what an argument of one call borrows leave it
    auto check_given_functions() -> void;
    // The same, worked out once for each function, none for one only declared
    // The signature of `fn` that tells apart several type parameters bound to one type, if it has
    // any
    [[nodiscard]] auto apart_signature(const instance& fn)
        -> stdx::option<const signature_regions&>;
    [[nodiscard]] auto known_signature(const instance& fn)
        -> stdx::option<const signature_regions&>;
    // How an impl's method promises less, or asks more, than the `required` one
    [[nodiscard]] static auto unmet_requirement(const signature_regions& given,
                                                const signature_regions& required)
        -> stdx::option<region_misfit>;
    // Whether a value of `type` is a `Result` or an `Option`
    [[nodiscard]] auto may_fail(const types::type& type) const -> bool;
    // The parameters the result of `fn` borrows from, as `` `x` or `y` ``
    [[nodiscard]] auto describe_borrows(const instance& fn) -> stdx::option<std::string>;

  private:
    // Where a type is written, which says what the names in it stand for
    // What declares the type parameters that are in scope around a type
    struct type_maker {
        gsl::not_null<const unit*> u;
        inst_id                    inst;
        std::vector<inst_id>       params;
    };

    struct alias_call;

    struct reading {
        gsl::not_null<const unit*>   u;
        stdx::option<const nominal&> self{};
        // The impl around a method, whose own regions name its target's
        stdx::option<const impl_instance&> impl{};
        // Whether `@This()` is what an interface's method gives, which each impl's type decides
        bool any_self{false};
        // A function's parameters and what each is known to say, for a `@TypeOf(x)` after them
        gsl::span<const inst_id>                  params{};
        gsl::span<const std::vector<region_term>> param_terms{};
        // Their types, none for a pack or one known at compile time
        gsl::span<const stdx::option<const types::type&>> param_types{};
        // What a type parameter that isn't one of `params` is of
        stdx::option<type_maker> maker{};
        // The call whose arguments the parameters of an alias stand for
        stdx::option<const alias_call&> alias{};
    };

    // `Res(X)` of a `const Res = fn(comptime T: type): type { return Result(T, E); }`
    struct alias_call {
        gsl::span<const inst_id>      params;
        gsl::span<const ref>          args;
        gsl::not_null<const reading*> from;
    };

    // A part of a parameter, by its type and what each slot of that is
    struct typed_terms {
        gsl::not_null<const types::type*> type;
        std::vector<region_term>          terms;
    };

  private:
    // The types an interface's methods take to make a `@This()`, as `From(S)` takes an `S`
    [[nodiscard]] auto makes_self_from(const types::type& iface)
        -> std::vector<gsl::not_null<const types::type*>>;
    auto add_slots(const types::type& t, std::vector<region_slot>& out) -> void;
    // Adds the slot of the borrow `t` is, then those of what it borrows
    auto add_borrow(const types::type& t, const types::type& reached, std::vector<region_slot>& out)
        -> void;
    // What `n` borrows in fields that name no region
    [[nodiscard]] auto borrows_unnamed(const nominal& n) -> hidden_borrow;
    // The slot of each region `n` declares, by what its fields do with it
    [[nodiscard]] auto declared_slots(const nominal& n) -> std::vector<region_slot>;
    // Whether a value of `n` owns memory, by a field's `'self` or a field that does
    [[nodiscard]] auto owns_memory(const nominal& n) -> bool;
    // What the constructor that made `n` was given, in order, none for one that is no type
    [[nodiscard]] auto argument_types(const nominal& n)
        -> std::vector<stdx::option<const types::type&>>;

    // Appends one term for each slot of `t`, which `written` evaluated to
    auto read(const reading& in, ref written, const types::type& t, std::vector<region_term>& out)
        -> void;
    // What `written`, such as `self.items[0]`, is of a parameter, none for anything computed
    [[nodiscard]] auto part_of_param(const reading& in, ref written) -> stdx::option<typed_terms>;
    // The same for a type taken from a parameter's, as `@typeInfo(@TypeOf(x)).slice.child` is
    [[nodiscard]] auto part_of_type(const reading& in, ref written) -> stdx::option<typed_terms>;
    auto               read_body(const reading&            in,
                                 gsl::span<const inst_id>  body,
                                 const types::type&        t,
                                 std::vector<region_term>& out) -> void;
    auto               read_nominal(const reading&            in,
                                    inst_id                   named,
                                    const nominal&            n,
                                    gsl::span<const ref>      args,
                                    std::vector<region_term>& out) -> void;
    auto fill(region_term::kind what, const types::type& t, std::vector<region_term>& out) -> void;
    // The same for each type that the constructor of `n` was given
    auto               hold_arguments(const nominal& n, std::vector<region_term>& out) -> void;
    [[nodiscard]] auto maker_of(const nominal& n) const -> stdx::option<type_maker>;
    [[nodiscard]] auto maker_of(const impl_instance& impl) const -> type_maker;
    // Which type parameter `inst`, read as `in` says, is or captures
    [[nodiscard]] auto origin_of(const reading& in, inst_id inst) const
        -> stdx::option<type_origin>;
    // Whether every field of `n` says which argument it holds, where two of them are one type
    [[nodiscard]] auto tells_apart(const nominal& n) -> bool;
    [[nodiscard]] auto written_terms(const nominal& n, usize field) -> std::vector<region_term>;
    // What a type parameter's value holds, slot by slot
    auto                      hold(const types::type& t, std::vector<region_term>& out) -> void;
    [[nodiscard]] static auto term_of(const unit& u, const uir::region_ref& region) -> region_term;
    // What each slot of a method's receiver type is
    [[nodiscard]] auto self_terms(const reading& in, const types::type& self)
        -> std::vector<region_term>;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
