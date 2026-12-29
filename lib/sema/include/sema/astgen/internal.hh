#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "sema/astgen/astgen.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema::astgen {

// Every stage here reads and writes UIR, so its names are used unqualified
using namespace uir;

using decl_info = uir::decl;

enum class binding_kind : u8 {
    VALUE, // read as is: a `let`, local `const`, parameter, or capture
    PLACE, // a `let mut`, read through a load and written through a store
    DECL,  // a module or namespace declaration
    FIELD, // an aggregate field, reachable only through an instance
    LABEL,
};

struct binding {
    std::string_view           name{};
    binding_kind               kind{binding_kind::VALUE};
    ref                        value{};
    stdx::option<decl_id>      decl{};              // a DECL binding's declaration
    bool                       mutable_decl{false}; // a `let mut` declaration, a place when written
    source_location            at{};
    u64                        seq{0}; // declaration order, which a defer copy's view is cut at
    stdx::option<ast::node_id> name_node{}; // Where the LSP finds a local's decl name
    // A capture clause's `n = e`, which the body can't write
    bool is_capture_copy{false};
    // The name of the aggregate `value` declares, read inside it
    bool is_own_type{false};
    // A method called on a value, which a local's name may hide
    bool takes_self{false};
    // Whether its scope may have to drop it, which what it was declared with can rule out
    bool drops{true};
};

enum class scope_kind : u8 {
    MODULE,
    NAMESPACE,
    FUNCTION,
    BLOCK,
    TEST,
};

// How one boundary takes a name it captures
struct capture_mode {
    bool by_ref{false};        // `&mut x`, written or listed
    bool shared{false};        // `&x`, the original read-only
    bool owned{false};         // `mut x`, a copy the body changes across calls
    bool explicit_copy{false}; // `x` listed, kept a copy whatever its type
    bool moved{false};         // `move x`, the value itself, taken from the binding
    bool receiver{false};      // by reference only for a method call, which Sema may make a copy
};

// A name a function or aggregate reads from an enclosing function
struct capture_slot {
    std::string_view name{};
    bool             by_ref{false};
    // Read for more than its `.len` or its type
    bool reads_value{false};
    // Read for its `.len`, which a slice only knows from its value
    bool reads_len{false};
    bool shared{false};
    bool owned{false};
    bool explicit_copy{false};
    bool moved{false};
    // Borrowed only as a method's receiver, never written otherwise
    bool receiver_only{true};
    // A capture clause's `n = e`, whose value the enclosing function computes
    stdx::option<ref> init{};
};

// A capture clause's entry, by the name it lists
struct listed_capture {
    ast::closure_capture::mode how{ast::closure_capture::mode::COPY};
    source_location            at{};
};

// A local declared further on in its block
struct later_declaration {
    source_location at{};
    bool            is_type{false};
};

struct scope {
    scope_kind       kind{scope_kind::BLOCK};
    bool             is_boundary{false};  // a function, or an aggregate's namespace
    bool             is_aggregate{false}; // members reached through a type, exempt from shadowing
    bool             is_impl{false};  // an impl's namespace, a module-level item with no captures
    std::string_view type_name{};     // the aggregate's declared name, which members can't take
    stdx::option<binding> own_type{}; // a local type's name inside itself, which a member may hide

    std::vector<binding>                                              bindings;
    ankerl::unordered_dense::map<std::string_view, u32>               index;
    ankerl::unordered_dense::map<std::string_view, later_declaration> later; // declared further on

    std::vector<capture_slot>                           captures;
    ankerl::unordered_dense::map<std::string_view, u32> capture_index;
    ankerl::unordered_dense::set<std::string_view>      mutated; // assigned or `&mut`-ed inside
    // A literal's capture clause, which sets how it takes each name it lists
    ankerl::unordered_dense::map<std::string_view, listed_capture> listed;
    // The methods called on each name inside, any of which may take `&mut self`
    ankerl::unordered_dense::map<std::string_view, std::vector<std::string_view>> receivers;
};

// A name's binding, and the capture boundaries between it and the use, innermost first
struct lookup_hit {
    binding                            found;
    std::vector<gsl::not_null<scope*>> crossed;
};

struct used_before_declaration {
    source_location declared_at;
    // The local type whose body names the later one, when that is a type too
    stdx::option<std::string_view> from_type{};
};

using lookup_result = stdx::variant<stdx::monostate, lookup_hit, used_before_declaration>;

// What an exit runs as it leaves a scope
enum class pending_kind : u8 {
    DEFER,   // a `defer` or an `errdefer`
    LOCAL,   // drops a local
    TEMPS,   // drops the temporaries of an unfinished statement or condition
    SUBJECT, // drops what an arm left of the value tested
};

struct defer_entry {
    ast::node_id      stmt;
    pending_kind      kind{pending_kind::DEFER};
    bool              is_errdefer{false};
    u64               visible_seq{0}; // bindings declared after the defer stay out of its copies
    stdx::option<ref> cursors{};      // a `for (...) |x| .await`'s cursors, ended on the way out
    ref               made{};         // the local, the `temps` or the construct to drop from
    u32               arm{0};         // which arm of the construct is being left
};

// Where a `break` or `continue` can land
struct jump_target {
    inst_id                        inst;
    stdx::option<std::string_view> label;
    bool                           is_loop{false};
    usize                          defer_height{0};
    // What a `continue` leaves, less than a `break` when the step still reads the captures
    stdx::option<usize> repeat_height{};
    // Whether the `else` of a loop that unwraps is being lowered, where no turn is left to go on to
    bool unwrapped_none{false};
};

// A region list in scope, and what takes it out again
template <typename Leave> struct region_list {
    stdx::option<region_scope_id> scope;
    Leave                         leave;
};

// What a function body tracks while it's lowered
struct function_state {
    bool                     allows_return{false}; // a function body, not a test or comptime decl
    bool                     allows_defer{false};
    bool                     testing{false}; // a test, or a `@[testing]` function
    std::vector<defer_entry> defers{};
    std::vector<jump_target> targets{};
    usize                    target_floor{0}; // targets below it are outside the defer body
    bool                     in_defer{false};
    bool                     has_errdefer{false};
    bool                     generator{false}; // a `gen fn`, which may `yield`
    bool                     async_fn{false};  // an `async fn`, which may `.await`
    // The errdefers some failure path copied, by statement
    std::vector<u32> copied_errdefers{};
};

// How an expression's result is wanted
enum class use : u8 {
    VALUE,
    PLACE,  // a pointer to it, for a store, `&`, or a method's receiver
    MUTATE, // a place the code writes through, which makes a closure capture it by reference
};

class generator {
  public:
    generator(const mod::module_t& mod, const settings& cx);

    [[nodiscard]] auto run() -> lowered;

  private:
    struct place_result {
        ref  value;
        bool is_place{false};
    };

    // A module-level item waiting for its bodies once every name is declared
    struct pending_decl {
        decl_id      decl;
        ast::node_id node;
        // An impl a `@[derive(...)]` on the declaration `node` writes, of this interface
        stdx::option<ast::expr_handle> derives{};
        // The declaration a derived impl's target is
        stdx::option<decl_id> derived_type{};
    };

    // A name a match arm's patterns bind, in the order the arm first binds it
    struct named_capture {
        std::string_view name{};
        ast::capture_t   capture;
        source_location  at{};
    };

    // The names one arm binds: every alternative shares the slots, but none binds a name twice
    struct pattern_slots {
        ankerl::unordered_dense::set<std::string_view>      alternative;
        ankerl::unordered_dense::map<std::string_view, u32> by_name;
        std::vector<named_capture>                          order;
    };

    // Switches the body new instructions are appended to, restoring it on scope exit
    class body_guard {
      public:
        body_guard(generator& gen, std::vector<inst_id>& body) noexcept
            : gen_{gen}, previous_{std::exchange(gen.body_, &body)} {}
        ~body_guard() noexcept { gen_.body_ = previous_; }
        MAKE_PINNED(body_guard);

      private:
        generator&                           gen_;
        gsl::not_null<std::vector<inst_id>*> previous_;
    };

    // Marks the arms `comptime` may prune, where an undeclared name is Sema's to report
    class prunable_guard {
      public:
        prunable_guard(generator& gen, bool active) noexcept : gen_{gen}, active_{active} {
            if (active_) { ++gen_.prunable_depth_; }
        }
        ~prunable_guard() noexcept {
            if (active_) { --gen_.prunable_depth_; }
        }
        MAKE_PINNED(prunable_guard);

      private:
        generator& gen_;
        bool       active_;
    };

    // Pushes a scope for the guard's lifetime
    class scope_guard {
      public:
        scope_guard(generator& gen, scope_kind kind) : gen_{gen} { gen.push_scope(kind); }
        ~scope_guard() noexcept { gen_.pop_scope(); }
        MAKE_PINNED(scope_guard);

        [[nodiscard]] auto get() const noexcept -> scope& { return *gen_.scopes_.back(); }

      private:
        generator& gen_;
    };

    struct step_frame {
        ankerl::unordered_dense::map<std::string_view, u32>       uses;
        std::vector<std::pair<std::string_view, source_location>> stepped;
    };

    struct step_scope {
        generator& gen;
        explicit step_scope(generator& g) : gen{g} { gen.step_frames_.emplace_back(); }
        ~step_scope() { gen.close_step_frame(); }
        step_scope(const step_scope&)                    = delete;
        auto operator=(const step_scope&) -> step_scope& = delete;
    };

    // `name.method(...)` calls, by where they are
    struct receiver_site {
        source_location  at;
        std::string_view name;
        std::string_view method;
    };

    // A variable an inferred capture copied, and the closure's binding that holds the copy
    struct copied_capture {
        u32              closure{0}; // the closure binding's value
        ast::node_id     literal;    // the closure literal, whose capture clause a fix edits
        std::string_view closure_name;
        std::string_view name;
        source_location  made_at;
        source_location  closure_at;
        usize            function_depth{0};
        std::vector<u32> loops; // the loops around the closure's binding
    };

    // A write to a copied variable after the copy, which a later use of the closure reports
    struct stale_write {
        copied_capture   copy;
        source_location  at;
        usize            function_depth{0};
        std::vector<u32> loops;
        // A method call on the variable, a write only if Sema finds it takes `self` mutably
        stdx::option<inst_id> receiver_call{};
    };

    // Uses of a closure holding copies, which a later write in a loop around them reaches
    struct closure_use {
        source_location  at;
        usize            function_depth{0};
        std::vector<u32> loops;
    };

    // Whether a region bounds another rather than saying where a borrow lives
    enum class region_use : u8 {
        BORROW,
        BOUND,
    };

    // How a declaration's attributes say its type's values are released
    struct ownership_marks {
        bool                           move_only{false};    // `@[move_only]`
        bool                           must_release{false}; // `@[must_release]`, with no condition
        bool                           allocator{false};    // `@[allocator]`
        stdx::option<ast::expr_handle> released_when{};     // the condition of one that has it
        // The attribute, for a function whose `return` turns out to write no type for it to mark
        stdx::option<source_location> at{};
    };

    // Where a statement's temporaries begin, and what was pending there
    struct temps_mark {
        ref          marker;
        ast::node_id at;
        usize        height;
        usize        first; // the marker's place in its body
    };

  private:
    // regions.cc: region lists, and the regions types name
    // Puts `params` in scope while alive, checking their names and then their bounds
    [[nodiscard]] auto declare_regions(const std::vector<ast::region_param>& params) -> auto {
        const auto scope{open_regions(params)};
        return region_list{scope, gsl::finally([this, scope] {
                               if (scope) { region_scopes_.pop_back(); }
                           })};
    }
    [[nodiscard]] auto open_regions(const std::vector<ast::region_param>& params)
        -> stdx::option<region_scope_id>;
    [[nodiscard]] auto find_region(std::string_view name) const -> stdx::option<region_ref>;
    // Reports each region of `scope` nothing names
    auto report_unused_regions(stdx::option<region_scope_id> scope) -> void;
    // Whether one of `types` may hold a raw pointer, whose region no type can name
    [[nodiscard]] auto may_hold_pointer(gsl::span<const inst_id> type) const -> bool;
    [[nodiscard]] auto resolve_region(const ast::region_name& region,
                                      region_use              use = region_use::BORROW)
        -> stdx::option<region_ref>;
    // Marks what `made` names, leaving out a region that is reported instead
    auto name_regions(ref made, gsl::span<const ast::region_name> regions) -> void;
    auto name_region(ref made, const ast::region_name& region) -> void {
        name_regions(made, gsl::span{&region, 1});
    }
    // `Words<'a>`: `named` with the regions written after it, or as it is when none are
    template <typename ID> [[nodiscard]] auto with_regions(ref named, ID id) -> ref {
        return given_regions(named, ast_.region_args_of(id), id);
    }
    [[nodiscard]] auto given_regions(ref named, gsl::span<const ast::region_name> args, source src)
        -> ref;
    // Checks the regions a `where` clause names, keeping its bounds on an outer list's
    [[nodiscard]] auto lower_region_bounds(const std::vector<ast::where_item>&   items,
                                           const std::vector<ast::region_param>& own,
                                           bool is_function) -> region_requirements;

    // astgen.cc: modules, declarations, namespaces
    auto lower_roots() -> void;
    auto declare_module_items(const std::vector<ast::stmt_handle>& items,
                              std::vector<pending_decl>&           pending) -> void;
    auto declare_module_item(ast::stmt_handle item, std::vector<pending_decl>& pending) -> void;
    auto lower_pending(const pending_decl& item) -> void;
    auto lower_decl_bodies(decl_id id, const ast::decl_stmt& decl) -> void;
    auto add_root_decl(decl_info d, ast::node_id node, std::vector<pending_decl>& pending)
        -> decl_id;
    // Reports a `pub(mod)` name at `at` in a file no module holds
    auto check_access(ast::access_level level, ast::node_id at) -> void;
    // `owner` is the namespace's instruction, none for the module
    auto add_value_decl(const ast::decl_stmt& decl, ast::node_id node, stdx::option<inst_id> owner)
        -> decl_id;
    auto add_import_decl(ast::node_id            node,
                         const ast::import_stmt& import,
                         stdx::option<inst_id>   owner) -> decl_id;
    // Loads an imported module, reporting a path or name that doesn't load, and records it
    auto add_import(ast::node_id node, const ast::import_stmt& import) -> import_id;
    auto lower_test(decl_id id, const ast::test_stmt& test) -> void;
    // A test's reported name: its subject qualified by the module and the aggregates it's in,
    // then its description, or none for a bare `test { }` at the top level
    [[nodiscard]] auto test_name(const ast::test_stmt& test) -> stdx::option<std::string>;
    auto               lower_impl(decl_id id, const ast::impl_stmt& impl) -> void;
    auto               check_top_level_statement(ast::node_id id) -> bool;
    auto check_decl_modifiers(ast::node_id id, const ast::decl_stmt& decl, bool function_local)
        -> void;
    [[nodiscard]] static auto decl_flags_of(const ast::decl_stmt& decl) -> decl_flags;
    // The selected items of a `@cfg` chain, chosen once per node
    [[nodiscard]] auto selected_items(ast::node_id id, const ast::cfg_stmt& cfg)
        -> const std::vector<ast::stmt_handle>&;
    // Whether the build keeps the statement `id`
    [[nodiscard]] auto configured_in(ast::node_id id) -> bool;
    // Reports a `cfg(testing)` or `cfg(!testing)` that `@[testing]` says better or contradicts
    auto check_testing_predicate(const ast::attribute_list& attributes,
                                 ast::expr_handle           predicate,
                                 bool                       test_only) -> void;
    // Remembers the name a `@[testing]` item left out of this build declares
    auto note_test_only(ast::node_id id) -> void;
    // Statements with each `@cfg` chain replaced by its selected items
    [[nodiscard]] auto spliced(const std::vector<ast::stmt_handle>& items)
        -> std::vector<ast::stmt_handle>;
    // `fields_of` keeps the arm each group selected, which Sema splices the AST's fields by
    template <typename Group, typename Item>
    [[nodiscard]] auto spliced_group(const std::vector<Item>&  items,
                                     const std::vector<Group>& groups,
                                     stdx::option<inst_id>     fields_of = stdx::none)
        -> std::vector<Item>;
    auto lower_attributes(const stdx::option<ast::attribute_list>& attributes,
                          stdx::option<bool>                       routed,
                          std::vector<inst_id>&                    into,
                          bool                                     on_decl = false) -> void;
    // Every assignment and `&mut` / `^mut` in the module, by where it is and the name it writes
    auto collect_mutation_sites() -> void;
    // The names a function literal writes, which its closure captures by reference
    [[nodiscard]] auto mutated_within(ast::node_id fn) const
        -> ankerl::unordered_dense::set<std::string_view>;

    // scopes.cc
    auto push_scope(scope_kind kind) -> scope&;
    auto pop_scope() noexcept -> void;
    // `may_shadow` is for names nothing reads, like a bodyless signature's parameters
    auto declare(std::string_view name, source_location at, binding b, bool may_shadow = false)
        -> bool;
    auto               declare_member(std::string_view name, source_location at, binding b) -> bool;
    auto               announce_later(const std::vector<ast::stmt_handle>& statements) -> void;
    [[nodiscard]] auto lookup(std::string_view name) -> lookup_result;
    [[nodiscard]] auto shadowed(std::string_view name) const -> stdx::option<source_location>;
    [[nodiscard]] auto next_seq() noexcept -> u64 { return ++seq_; }
    [[nodiscard]] auto visible(const binding& b) const noexcept -> bool;
    // A captured name as the innermost boundary sees it, adding the slots it needs on the way
    [[nodiscard]] auto capture_ref(const lookup_hit& hit, use u, const source& src) -> ref;
    [[nodiscard]] static auto
    capture_slot_of(scope& boundary, std::string_view name, capture_mode how) -> u32;
    // The methods called on each name inside `fn`
    [[nodiscard]] auto receivers_within(ast::node_id fn) const
        -> ankerl::unordered_dense::map<std::string_view, std::vector<std::string_view>>;
    // Validates a literal's capture list and evaluates its `n = e` bindings in-place
    [[nodiscard]] auto lower_capture_clause(const ast::function_expr& fn)
        -> std::vector<stdx::option<ref>>;
    // Remembers which closure copied which variable, for a write to it the closure won't see
    auto note_copies(ast::node_id                        literal,
                     const std::vector<capture_slot>&    captures,
                     stdx::option<const ast::decl_stmt&> decl) -> void;
    // Checks `written`/`used` vs. closure copies (`receiver_call` writes if Sema sees mut `self`)
    auto note_write(const binding&        written,
                    source_location       at,
                    stdx::option<inst_id> receiver_call = stdx::none) -> void;
    auto note_closure_use(const binding& used, source_location at) -> void;
    // Whether a name used now only has its type taken where it crosses `boundary`
    [[nodiscard]] auto only_typed(const scope& boundary) const -> bool;
    [[nodiscard]] auto in_function() const noexcept -> bool;
    [[nodiscard]] auto in_test() const noexcept -> bool;
    // What reads a binding where no boundary is between them
    [[nodiscard]] auto bound_value(const binding& b, source src) -> ref;
    // The captures `boundary` collected, each resolved in its enclosing scope
    [[nodiscard]] auto outer_captures(const scope& boundary, source src) -> std::vector<ref>;

    // astgen_expr.cc
    // Records what `use` resolved to for the LSP, or that it is a declared name
    auto               note_name(const source& use, const binding& b) -> void;
    auto               note_declared(ast::node_id name) -> void;
    [[nodiscard]] auto expr(ast::expr_handle h) -> ref;
    // `expr` without the regions written after a type's name
    [[nodiscard]] auto unregioned_expr(ast::expr_handle h) -> ref;
    // None when the operand is absent
    [[nodiscard]] auto optional_expr(stdx::option<ast::expr_handle> h) -> stdx::option<ref>;
    [[nodiscard]] auto place(ast::expr_handle h, use u, bool assigned = false) -> place_result;
    // The place a field or an element is taken from, which a write changes only part of
    [[nodiscard]] auto place_of_part(ast::expr_handle h, use u) -> place_result;
    // The field `@field(x, "name")` names, when its name is a string literal
    [[nodiscard]] auto field_builtin_name(ast::node_id id) const -> stdx::option<std::string_view>;
    [[nodiscard]] auto
    identifier(const source& src, source_location at, std::string_view name, use u) -> place_result;
    [[nodiscard]] auto identifier_node(ast::node_id id, use u) -> place_result;
    [[nodiscard]] auto primitive_named(std::string_view name, syntax::token_type_t type, source src)
        -> stdx::option<ref>;
    [[nodiscard]] auto int_literal(ast::node_id id) -> ref;
    [[nodiscard]] auto call(const source& src, source_location at, const ast::call_expr& node)
        -> ref;
    [[nodiscard]] auto unregioned_call(const source& src, const ast::call_expr& node) -> ref;
    // The local `__ghoti_f@default<n>` a call of local `f` with `n` arguments goes to
    [[nodiscard]] auto local_default_wrapper(const ast::call_expr& node)
        -> stdx::option<std::string_view>;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::binary_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::assignment_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::call_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::dot_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::index_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::range_expr& node) -> ref;
    [[nodiscard]] auto range(ast::node_id id, const ast::range_expr& node, u32 bits) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::initializer_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::array_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::if_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::match_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::label_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::while_loop_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::do_while_loop_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::infinite_loop_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::for_loop_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::unwrap_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::with_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::step_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::asm_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::cfg_value_expr& node) -> ref;
    [[nodiscard]] auto lower_node(ast::node_id id, const ast::function_expr& node) -> ref;
    [[nodiscard]] auto type_of(source src, const ast::call_expr& node) -> ref;
    // A `@compiles` or `@compileErrors` call, which keeps what lowering its block reports
    [[nodiscard]] auto probe(source src, syntax::builtin_t builtin, const ast::call_expr& node)
        -> ref;
    [[nodiscard]] auto call_args(const ast::call_expr& call)
        -> std::pair<std::vector<ref>, std::vector<u32>>;
    [[nodiscard]] auto builtin_call(const source&         src,
                                    ast::node_id          callee,
                                    syntax::builtin_t     builtin,
                                    const ast::call_expr& node) -> ref;
    // An arm's body yielding its value, or void for a statement's arm
    [[nodiscard]] auto arm_value(ast::stmt_handle arm, bool discarded = false)
        -> std::vector<inst_id>;
    // An expression statement, whose value must be void unless it is a statement form
    auto statement_expr(ast::expr_handle expression, ast::node_id at) -> void;
    // `copies` makes a `|mut x|` capture's local copy here, which only a body that runs can hold
    auto bind_capture(const ast::capture_t& capture, u32 slot, source src, bool copies = true)
        -> void;
    // A `let mut` local named `name` holding `bound`, which `|mut x|` binds in place of the value
    auto mutable_copy(std::string_view name, ref bound, ast::node_id at, bool shadows) -> void;
    [[nodiscard]] auto pattern(ast::node_id id, pattern_slots& slots) -> ref;
    // A body yielding the expression's value
    [[nodiscard]] auto value_body(ast::expr_handle h) -> std::vector<inst_id>;
    // The same for one the program runs, which drops its temporaries before it yields
    [[nodiscard]] auto runtime_body(ast::expr_handle h) -> std::vector<inst_id>;
    // Reserves a loop and makes it the innermost jump target, taking any pending label
    [[nodiscard]] auto begin_loop(ast::node_id id, bool is_loop) -> inst_id;
    [[nodiscard]] auto loop_label() const -> std::string_view;

    // astgen_stmt.cc
    // Returns true when the statement never falls through
    auto stmt(ast::stmt_handle h) -> bool;
    auto block_statements(const std::vector<ast::stmt_handle>& statements) -> bool;
    auto local_decl(ast::node_id id, const ast::decl_stmt& decl) -> void;
    auto break_stmt(ast::node_id id, const ast::break_stmt& node) -> void;
    auto continue_stmt(ast::node_id id, const ast::continue_stmt& node) -> void;
    auto return_stmt(ast::node_id id, const ast::return_stmt& node) -> void;
    auto yield_stmt(ast::node_id id, const ast::yield_stmt& node) -> void;
    // Whether `decl` is a `@[pinned]` struct, reporting the attribute anywhere else
    [[nodiscard]] auto pins_struct(const ast::decl_stmt& decl) -> bool;
    // Whether `decl` is a struct `@[layout(.declared)]` keeps in declaration order
    [[nodiscard]] auto keeps_declared_layout(const ast::decl_stmt& decl) -> bool;
    // What an errdefer captures: the residual, or in an `async fn` an `Option` of it
    [[nodiscard]] auto captured_residual(ref residual, ast::node_id at) -> ref;
    [[nodiscard]] auto await_expr(ast::node_id id, const ast::await_expr& node) -> ref;
    // What marks a declaration has, reporting each that can't apply to it
    [[nodiscard]] auto marks_of(const ast::decl_stmt& decl) -> ownership_marks;
    // The flags of a parameter whose attributes end what was borrowed from inside it
    [[nodiscard]] static auto ending_flags(const stdx::option<ast::attribute_list>& on) -> u32;
    // Reports a `@[releases]` given anything but `.on_success`, or that on what isn't a parameter
    auto check_on_success(const ast::attribute& marked, bool is_param) -> void;
    // Reports a `@[releases]` or `@[invalidates]` on something that doesn't take a `&mut`
    auto check_releases(const stdx::option<ast::attribute_list>& on,
                        stdx::option<ast::type_modifier>         given,
                        bool                                     is_param,
                        bool                                     is_slice = false) -> void;
    // Lowers the condition of a `@[must_release(...)]` in the scope of the aggregate it marks
    [[nodiscard]] auto release_condition(const ownership_marks& marks) -> std::vector<inst_id>;
    // `move x`, whose operand must name a local or a parameter of the function it is in
    [[nodiscard]] auto move_expr(ast::node_id id, const ast::move_expr& node) -> ref;
    [[nodiscard]] auto awaits_in_async(ast::node_id id) -> bool;
    [[nodiscard]] auto await_value(ast::node_id id, place_result future) -> ref;
    [[nodiscard]] auto for_await(ast::node_id id, const ast::for_loop_expr& node) -> ref;
    auto               bind_items(const ast::for_loop_expr& node, ast::node_id id) -> void;
    [[nodiscard]] auto borrow_slot(ref slot, ast::node_id id) -> ref;
    [[nodiscard]] auto prelude_call(ast::node_id id, std::string_view helper, std::vector<ref> args)
        -> ref;
    [[nodiscard]] auto find_target(ast::node_id                                id,
                                   const stdx::option<ast::identifier_handle>& label,
                                   bool                                        loops_only,
                                   std::string_view stmt_name) -> stdx::option<jump_target>;
    // A block construct's body of statements in its own scope
    [[nodiscard]] auto scoped_block(ast::block_handle h, scope_kind kind = scope_kind::BLOCK)
        -> std::vector<inst_id>;
    // A block's statements declared into the innermost scope, which the caller owns
    [[nodiscard]] auto block_in_current_scope(ast::block_handle h) -> std::vector<inst_id>;

    // astgen_defer.cc
    auto push_defer(ast::node_id id, bool is_errdefer) -> void;
    // Runs the defers and drops above `height`, innermost first, with `residual` on a failure path
    // `carried` is what the exit takes with it, read before anything is dropped
    auto emit_defers(usize             height,
                     stdx::option<ref> residual,
                     stdx::option<ref> carried = stdx::none) -> void;
    auto emit_drops(std::vector<ref>&          locals,
                    stdx::option<ref>          carried,
                    stdx::option<ast::node_id> at) -> void;
    // Has the innermost scope drop `local` once its type is known to need it
    auto push_drop(ref local) -> void;
    // Whether `inst` may make a value nothing names
    [[nodiscard]] auto may_make_temporary(inst_id inst) const -> bool;
    // Begins a statement or a condition, whose temporaries go as `close_temps` ends it
    [[nodiscard]] auto open_temps(ast::node_id at) -> stdx::option<temps_mark>;
    // `carried` goes on past the end, and with `keeps` is a temporary of whatever is around it
    auto close_temps(const stdx::option<temps_mark>& mark,
                     std::vector<ref>                carried = {},
                     bool                            keeps   = false) -> void;
    // An operand whose other temporaries are gone before what tests it goes on
    [[nodiscard]] auto condition(ast::expr_handle h) -> ref;
    // Has every exit of arm `arm` of `construct` drop what the arm leaves of its subject
    auto push_subject(inst_id construct, u32 arm, ast::node_id at) -> void;
    auto emit_drop_temps(ref marker, std::vector<ref> carried, u32 bits, ast::node_id at) -> void;
    // How many defers and locals to drop are pending, which ends the scope opened here
    [[nodiscard]] auto defer_height() const noexcept -> usize {
        return functions_.empty() ? 0 : functions_.back().defers.size();
    }
    // Whether anything above `height` is a `defer` rather than a local to drop
    [[nodiscard]] auto has_defers(usize height) const -> bool;
    // Ends an arm whose captures were bound above `height`, dropping them before its value leaves
    auto end_arm(std::vector<inst_id>& body, usize height) -> void;
    // Leaves the scope opened at `height`, whose defers and locals no later exit reaches
    auto forget_defers(usize height) -> void;
    // Whether a declaration's type and value rule out anything to drop
    [[nodiscard]] static auto never_drops(const ast::decl_stmt& decl) -> bool;
    [[nodiscard]] static auto never_drops(ast::explicit_type_id type) -> bool;
    auto emit_defer(const defer_entry& entry, stdx::option<ref> residual) -> void;
    // Lowers the errdefers above `height` no failure path copied, so their bodies are checked
    auto               check_uncopied_errdefers(usize height) -> void;
    auto               emit_return(ast::node_id id, ref value) -> void;
    [[nodiscard]] auto has_errdefers(usize height) const -> bool;

    // astgen_types.cc
    [[nodiscard]] auto type(ast::explicit_type_id id) -> ref;
    [[nodiscard]] auto optional_type(stdx::option<ast::explicit_type_id> id) -> stdx::option<ref>;
    [[nodiscard]] auto type_inner(ast::explicit_type_id id) -> ref;
    // `type_inner` without the regions written after the name
    [[nodiscard]] auto unregioned_type(ast::explicit_type_id id) -> ref;
    [[nodiscard]] auto type_body(ast::explicit_type_id id) -> std::vector<inst_id>;
    // The type of a field, which may borrow from `'self`
    [[nodiscard]] auto field_type_body(ast::explicit_type_id id) -> std::vector<inst_id>;
    // The impls a module-level declaration's `@[derive(...)]` writes, queued after it
    auto declare_derives(ast::node_id               id,
                         const ast::decl_stmt&      decl,
                         decl_id                    declared,
                         std::vector<pending_decl>& pending) -> void;
    // Whether `@[derive(...)]` can apply to `decl`, reporting one that can't
    [[nodiscard]] auto derives_apply(const ast::decl_stmt& decl) -> bool;
    // The interfaces a nested or local declaration derives, which its aggregate carries
    [[nodiscard]] auto nested_derives(const ast::decl_stmt& decl) -> std::vector<ast::expr_handle>;
    // A nested or local declaration's function value, whose derives apply to the types it returns
    [[nodiscard]] auto lower_deriving_function(ast::expr_handle          value,
                                               const ast::function_expr& fn,
                                               const ast::decl_stmt&     decl) -> ref;
    // An `impl_decl` per derived interface, lowered where the aggregate is written
    [[nodiscard]] auto lower_aggregate_derives(gsl::span<const ast::expr_handle> derives)
        -> std::vector<std::vector<inst_id>>;
    static auto write_derives(record_writer&                           record,
                              const std::vector<std::vector<inst_id>>& derives) -> void;
    // `impl Interface for T {}`, or `impl(P...) Interface for T(P...)` for a type constructor
    auto lower_derived_impl(decl_id          id,
                            ast::node_id     decl_node,
                            ast::expr_handle iface,
                            decl_id          type_decl) -> void;
    // A `where` clause as (subject, bound) bodies
    [[nodiscard]] auto where_bodies(const std::vector<ast::where_item>& items)
        -> std::vector<std::pair<std::vector<inst_id>, std::vector<inst_id>>>;
    static auto
    write_where(record_writer&                                                            record,
                const std::vector<std::pair<std::vector<inst_id>, std::vector<inst_id>>>& bodies)
        -> void;
    [[nodiscard]] auto fn_type(ast::explicit_type_id id, const ast::explicit_function_type& fn)
        -> ref;
    // Pushes an aggregate's namespace scope and reserves its instruction
    [[nodiscard]] auto begin_aggregate(source src) -> inst_id;
    // Pops the namespace scope, returning its captures and what each is outside it
    [[nodiscard]] auto finish_aggregate(source src)
        -> std::pair<std::vector<capture_slot>, std::vector<ref>>;
    static auto        write_captures(record_writer&                   record,
                                      const std::vector<capture_slot>& captures,
                                      const std::vector<ref>&          outer) -> void;
    [[nodiscard]] auto struct_decl(const source& src, const ast::struct_expr& node) -> ref;
    [[nodiscard]] auto union_decl(const source& src, const ast::union_expr& node) -> ref;
    [[nodiscard]] auto enum_decl(const source& src, const ast::enum_expr& node) -> ref;
    [[nodiscard]] auto interface_decl(const source& src, const ast::interface_expr& written) -> ref;
    // `written` without the members its `@cfg` arms and `@[cfg(...)]`s leave out
    [[nodiscard]] auto configured_members(const ast::interface_expr& written)
        -> ast::interface_expr;
    // Declares and lowers an aggregate's members into the namespace owned by `inst`
    // An aggregate's `tests` are root `test` decls lowered in its scope
    [[nodiscard]] auto namespace_members(inst_id                           inst,
                                         const ast::member_list&           members,
                                         gsl::span<const ast::stmt_handle> tests = {})
        -> std::vector<decl_id>;
    // `member` is the attributes of an interface's method, which no declaration holds
    auto lower_function(ast::node_id                             id,
                        const ast::function_expr&                fn,
                        stdx::option<const ast::decl_stmt&>      decl   = stdx::none,
                        const stdx::option<ast::attribute_list>& member = stdx::none) -> ref;
    auto lower_param(const ast::function_expr::parameter& param,
                     u32                                  extra_flags,
                     bool                                 bodyless = false) -> ref;

    // Instruction emission
    auto add(tag t, data d, source src) -> ref;
    // An absent operand is stored as `well_known::none`
    auto add_un(tag t, stdx::option<ref> operand, u32 aux, source src) -> ref;
    auto add_bin(tag t, stdx::option<ref> lhs, stdx::option<ref> rhs, source src) -> ref;
    auto add_str(tag t, std::string_view text, source src) -> ref;
    auto add_pl(tag t, record_writer& record, source src) -> ref;
    auto add_pl(tag t, record_writer&& record, source src) -> ref {
        return add_pl(t, record, std::move(src));
    }
    // A placeholder bodies can refer to before its record is known
    [[nodiscard]] auto reserve(source src) -> inst_id;
    auto               fill_pl(inst_id inst, tag t, record_writer& record) -> void;
    auto fill_pl(inst_id inst, tag t, record_writer&& record) -> void { fill_pl(inst, t, record); }
    [[nodiscard]] auto writer() -> record_writer { return record_writer{out_}; }
    auto               yields(ref value, source src) -> void;

    template <typename... Args>
    auto
    report(source_location at, sema::error code, fmt::format_string<Args...> spec, Args&&... args)
        -> void {
        diags_.emplace_back(fmt::format(spec, std::forward<Args>(args)...), code, at);
    }
    // Reports `name` declared again at `at`, with a note under its earlier declaration
    auto report_redeclared(source_location  at,
                           sema::error      code,
                           std::string      message,
                           std::string_view name,
                           source_location  previous) -> void {
        const source_span earlier{previous, {previous.line, previous.column + name.size()}};
        sema::diagnostic  d{std::move(message), code, at};
        d.with_note("previous declaration is here", located_span{mod_.path, earlier});
        diags_.emplace_back(std::move(d));
    }
    // Where the identifiers a default parameter wrapper `decl`'s parser made up sit, if it is one
    [[nodiscard]] auto synthesized_location(const ast::decl_stmt& decl) const
        -> stdx::option<source_location>;
    // Whether a name at `at` was made up by the parser rather than written
    [[nodiscard]] auto is_synthesized_name(const source& at) const -> bool;

    [[nodiscard]] auto location_of(ast::node_id id) const -> source_location {
        return ast_.location_of(id);
    }
    [[nodiscard]] auto name_of(ast::identifier_handle h) const -> std::string_view;
    // Where an import's name is declared: its alias, or the statement when it has none
    [[nodiscard]] auto import_location(ast::node_id id, const ast::import_stmt& import) const
        -> source_location;

    // Reports a stepped variable its frame also used elsewhere, and drops the frame
    auto close_step_frame() -> void;
    // One statement, its expressions checked for stepped variables used twice
    auto stmt_inner(ast::stmt_handle h) -> bool;

    // Reports one stale write against the copy it misses
    auto report_stale(const copied_capture& copy,
                      source_location       write,
                      stdx::option<inst_id> receiver_call = stdx::none) -> void;

  private:
    const mod::module_t& mod_;
    const ast::AST&      ast_;
    const settings&      cx_;
    module_t             out_;
    sema::diagnostics    diags_;
    sema::cfg_evaluator  cfg_;

    std::vector<inst_id>                 root_body_; // instructions outside any body, never read
    gsl::not_null<std::vector<inst_id>*> body_{&root_body_};
    std::vector<stdx::box<scope>>        scopes_;
    std::vector<function_state>          functions_;
    u64                                  seq_{0};
    std::vector<std::pair<u64, u64>>     hidden_; // seq ranges a defer copy can't see
    ankerl::unordered_dense::map<usize, stdx::option<usize>> cfg_arms_;
    // Whether each statement with a `@[cfg(...)]` is part of the build, by its node
    ankerl::unordered_dense::map<usize, bool> cfg_decls_;
    // Names a `@[testing]` item would declare, so a use outside a test build says why it's gone
    ankerl::unordered_dense::set<std::string_view>            test_only_names_;
    std::vector<std::pair<source_location, std::string_view>> mutation_sites_;
    std::vector<receiver_site>                                receiver_sites_;

    ankerl::unordered_dense::map<u32, std::vector<copied_capture>> copies_;
    ankerl::unordered_dense::map<u32, std::vector<stale_write>>    stale_;
    ankerl::unordered_dense::map<u32, std::vector<closure_use>>    closure_uses_;

    bool in_match_alias_{false}; // a match's alias captures read the subject, not write it
    bool writing_part_{false};   // the name being lowered is written only in a field or element
    // Capture clause entries already reported
    ankerl::unordered_dense::set<std::pair<usize, usize>> reported_listings_;
    std::string_view      pending_type_name_;     // the declaration an aggregate value initializes
    stdx::option<binding> pending_own_type_;      // that declaration's name, when it is a body's
    bool                  pending_pinned_{false}; // the struct it initializes is `@[pinned]`
    ownership_marks       pending_marks_;         // the marks of the aggregate being lowered next
    bool pending_declared_{false}; // the struct it initializes is `@[layout(.declared)]`
    // The interfaces the aggregate being lowered next derives, and those a function's returns do
    std::vector<ast::expr_handle> pending_derives_;
    std::vector<ast::expr_handle> pending_fn_derives_;
    std::vector<ast::expr_handle> returned_derives_;
    bool                          derives_returned_{false}; // a `return` took the function's
    ownership_marks               pending_fn_marks_; // the marks of the function being lowered next
    ownership_marks returned_marks_;       // what the function being lowered marks its result with
    bool            marked_result_{false}; // whether one of its `return`s wrote a type to mark
    stdx::option<std::string_view> pending_label_; // a label waiting for the loop it names
    // The locals whose initializers are being lowered, named before they are bound
    std::vector<std::pair<std::string_view, source_location>> initializing_;
    // Each named test block's location, which a second test of the name points back at
    ankerl::unordered_dense::map<std::string, source_location> test_names_;
    // The declarations whose values are being lowered to qualify test names
    std::vector<std::string_view> decl_path_;
    // The names one statement or loop clause uses
    std::vector<step_frame> step_frames_;
    // the next `if` or `match` is a statement, whose arms have no value
    bool  statement_arms_{false};
    usize prunable_depth_{0}; // inside arms `comptime` may prune
    usize impl_depth_{0};     // inside an `impl`
    // The region lists around what is being lowered, innermost last
    std::vector<region_scope_id> region_scopes_;
    // Whether a field's type is being lowered, the one place that may borrow from `'self`
    bool in_field_type_{false};
    bool reading_len_{false}; // lowering the object of a `.len`
    // The scope depth a `@TypeOf` operand starts at, whose names outside it are only typed
    stdx::option<usize> typing_depth_;
    u32                 param_reads_{0}; // reads of the current function's own parameters
    bool deprecated_scope_{false};       // lowering a deprecated declaration or one inside it
    std::vector<name_use> names_;        // what each resolved name refers to, for the LSP
    // While lowering a default parameter wrapper, its name's location
    stdx::option<source_location> synthesized_at_;
};

} // namespace ghoti::sema::astgen
