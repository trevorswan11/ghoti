#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "ast/access_level.hh"
#include "ast/attributes.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/region.hh"
#include "support/diagnostic.hh"
#include "syntax/error.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti {

namespace ast { class parser; } // namespace ast

namespace ast {

class AST;

struct array_expr {
    stdx::option<expr_handle> size;
    bool                      null_terminated;
    bool                      mut_elements;
    bool                      is_type_expr; // `[]T` / `[N]T` with no `{ ... }` initializer
    bool                      items_force_break{false}; // trailing comma before `}`
    explicit_type_id          item_explicit_type;
    std::vector<expr_handle>  items;
    bool                      poly_elements{false}; // `[]mut? T`: the function's `mut?`

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// Mirrors `builtin.CallModifier`
enum class call_modifier : u8 {
    AUTO,
    NEVER_TAIL,
    NEVER_INLINE,
    ALWAYS_TAIL,
    ALWAYS_INLINE,
    COMPILE_TIME,
};

[[nodiscard]] auto call_modifier_from_name(std::string_view name) noexcept
    -> stdx::option<call_modifier>;
[[nodiscard]] auto call_modifier_name(call_modifier modifier) noexcept -> std::string_view;

struct call_expr {
    using argument = stdx::variant<expr_handle, explicit_type_id>;

    expr_handle           function;
    std::vector<argument> arguments;
    bool                  args_force_break{false}; // trailing comma before `)`
    // Parallel to `arguments`: true where that argument was written `expr...` (pack expansion).
    std::vector<bool> pack_expansions{};
    // `@call(modifier, f, args...)` parses as a call of `f` carrying the modifier
    stdx::option<expr_handle> modifier{};

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle function)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct asm_expr {
    // How each operand's constraint string is bound to a ghoti expression.
    //   inputs : `"{rdi}" = fd`     -> `value` holds the expression producing the input
    //   outputs: `"={rax}" = ret`   -> `value` holds the (mutable lvalue) to store the result into
    //   outputs: `"={rax}" = _`     -> `value` is none; the operand feeds `asm`'s own result
    struct operand {
        string_handle             constraint;
        stdx::option<expr_handle> value;
    };

    // Bare identifiers accepted inside the `options: ( ... )` clause.
    enum class option : u8 {
        VOLATILE,
        NORETURN,
        INTEL,
        ATT,
        ALIGN_STACK,
    };

    string_handle                  tmpl;
    stdx::option<explicit_type_id> result_type;
    std::vector<operand>           outputs;
    std::vector<operand>           inputs;
    std::vector<string_handle>     clobbers;
    std::vector<option>            options;
    // trailing comma before `)` in any of the `outputs`/`inputs`/`clobbers`/`options` lists
    bool operands_force_break{false};

    [[nodiscard]] auto has_option(option opt) const noexcept -> bool {
        return std::ranges::contains(options, opt);
    }

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct do_while_loop_expr {
    block_handle block;
    expr_handle  condition;
    bool         is_unrolled{false};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_unrolled)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// A `@cfg(...) ...` group inside an aggregate  body
template <typename Item> struct cfg_item_group {
    struct arm {
        stdx::option<expr_handle>     predicate; // unset on the trailing bare `else`
        std::vector<Item>             items;
        stdx::option<source_location> close; // the `}` of a braced body, for its comments
    };

    usize            position{0}; // index in the aggregate's item list this group expands at
    std::vector<arm> arms;
};

struct enum_expr {
    struct enumeration {
        identifier_handle         name;
        stdx::option<expr_handle> value;
    };

    using cfg_group        = cfg_item_group<enumeration>;
    using member_cfg_group = cfg_item_group<member_handle>;

    stdx::option<explicit_type_id> underlying;
    std::vector<enumeration>       enumerations;
    std::vector<cfg_group>         cfg_groups;
    bool                           non_exhaustive;
    bool                           enumerations_force_break{false}; // trailing comma before `}`
    usize                          wildcard_line{0};                // where `_` is written
    member_list                    members;
    std::vector<member_cfg_group>  member_cfg_groups;
    // The `test` blocks written among the members
    std::vector<stmt_handle> tests{};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `|v|`, `|mut v|`, `|&mut v|`, or `|_|`: a name a construct binds the value it hands to its body
struct capture_t {
    // Only meaningful when `capture` holds a real (non-discarded) identifier
    type_modifier            modifier;
    discardable_ident_handle payload;
    // `|.{ .x = |x| }|`: `payload` is then a hidden name for the value the pattern takes apart
    stdx::option<match_pattern_handle> pattern{};
    // `|mut v|`: a copy of the value the body may write to
    bool is_mut{false};
};

struct for_loop_expr {
    using capture_t = ast::capture_t;

    std::vector<expr_handle>  iterables;
    std::vector<capture_t>    captures;
    block_handle              block;
    stdx::option<stmt_handle> non_break;
    bool                      iterables_force_break{false}; // trailing comma before `)`
    bool                      captures_force_break{false};  // trailing comma before `|`
    bool                      is_unrolled{false};           // `unroll for (...)`
    bool                      is_await{false};              // `for (s) |x| .await`, over a stream

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_unrolled)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct self_parameter {
    type_modifier             modifier;
    identifier_handle         name;
    stdx::option<region_name> region{}; // `&'a self`
};

} // namespace ast

} // namespace ghoti

template <> struct stdx::nullable<ghoti::ast::self_parameter> {
    [[nodiscard]] static constexpr auto invalid() noexcept -> ghoti::ast::self_parameter {
        return {.modifier = {}, .name = stdx::nullable<ghoti::ast::identifier_handle>::invalid()};
    }

    [[nodiscard]] static constexpr auto is_valid(const ghoti::ast::self_parameter& self) noexcept
        -> bool {
        return stdx::nullable<ghoti::ast::identifier_handle>::is_valid(self.name);
    }
};

namespace ghoti::ast {

[[nodiscard]] auto try_parse_variadic_fn(ast::parser& parser)
    -> stdx::result<bool, syntax::diagnostic>;

// A capture after the current token, or none when no `|` follows
[[nodiscard]] auto try_parse_capture(ast::parser& parser)
    -> stdx::result<stdx::option<capture_t>, syntax::diagnostic>;

// A captured body runs inside the single arm that takes its capture's pattern apart
[[nodiscard]] auto wrap_captured_body(ast::parser&                   parser,
                                      const stdx::option<capture_t>& capture,
                                      stmt_handle                    body,
                                      bool                           is_comptime,
                                      bool                           is_statement) -> stmt_handle;

// Optional `callconv(.ident)` between the parameter list and the return-type colon
[[nodiscard]] auto try_parse_callconv(ast::parser& parser)
    -> stdx::result<calling_convention, syntax::diagnostic>;

// One entry of a closure's capture clause, `|x, mut y, &z, &mut w, move v, n = e|`
struct closure_capture {
    enum class mode : u8 {
        COPY,       // `x`: the value when the closure is made
        OWNED,      // `mut x`: a copy the body can change, kept across calls
        SHARED,     // `&x`: the original, read-only
        SHARED_MUT, // `&mut x`: the original, writable
        MOVE,       // `move x`: the value itself, which leaves `x` undefined outside
        MOVE_OWNED, // `move mut x`: the value itself, which the body can change
    };

    mode              how{mode::COPY};
    identifier_handle name;
    // `n = e` captures the value of `e`, evaluated where the closure is made
    stdx::option<expr_handle> init{};
};

// One item of a `where` clause
struct where_item {
    stdx::option<explicit_type_id> subject{};
    std::vector<explicit_type_id>  interfaces{}; // the interfaces a type must implement
    stdx::option<expr_handle>      condition{};  // a compile-time `bool` `(condition)`
    bool                           each{false};  // `Ts...: I`, every element of a pack
    stdx::option<region_name>      region{};     // the subject of `'f: 'ev`
    std::vector<region_name>       regions{};    // what the subject outlives
};

// What calling a function literal does: run it, or make a future or a generator
enum class function_kind : u8 {
    PLAIN,
    ASYNC,     // `async fn`
    GEN,       // `gen fn`
    ASYNC_GEN, // `async gen fn`
};

struct function_expr {
    struct parameter {
        discardable_ident_handle       name;
        stdx::option<explicit_type_id> explicit_type;
        bool                           is_comptime{false};
        bool                           is_pack{false}; // `rest...` / `rest: impl I...`
        // `is_comptime` may also be inferred
        bool is_comptime_written{false};
        // Where the body reads an inferred `comptime` param at compile time
        stdx::option<ast::node_id> comptime_read{};
        bool                       comptime_read_in_const{false};
        // The body assigns to the parameter or takes its address
        bool                      is_written{false};
        stdx::option<expr_handle> default_value{};
        // `@[...]` ahead of the parameter
        stdx::option<attribute_list> attributes{};

        // Whether the parameter is annotated `type`
        [[nodiscard]] constexpr auto spells_type() const noexcept -> bool {
            return explicit_type &&
                   explicit_type->get_token_type() == syntax::token_type_t::TYPE_TYPE;
        }
    };

    // The parameter's `auto` type must infer to a type that implements every interface in
    // `interfaces`.
    struct impl_bound {
        u32                           param_index;
        std::vector<explicit_type_id> interfaces; // `w: impl I` / `w: impl (A + B)`
        std::vector<region_name>      regions{};  // `'a` in `w: impl (A + 'a)`
    };

    stdx::option<self_parameter> self;
    std::vector<parameter>       parameters;
    explicit_type_id             explicit_return_type;
    stdx::option<block_handle>   body;
    bool                         variadic;
    bool                         is_type_expr{false};
    bool                         params_force_break{false};
    calling_convention           conv{calling_convention::AUTO};
    bool                         has_explicit_conv{false};
    bool                         is_extern{false}; // `extern fn(...): R` bodyless type value
    std::vector<impl_bound>      impl_bounds{};
    // `: impl I` / `: impl (A + B)`, its return type stored desugared to `auto`
    std::vector<explicit_type_id> return_bound{};
    std::vector<region_name>      return_regions{}; // `'a` in `: impl (A + 'a)`
    function_kind                 kind{function_kind::PLAIN};
    stdx::option<attribute_list>  attributes{};
    stdx::option<node_id>         declaring_decl{}; // set when this literal initializes a decl
    // A literal's capture clause, between its return type and its body
    std::vector<closure_capture> captures{};
    bool                         captures_force_break{false}; // trailing comma before `|`
    // `where T: A + B, (cond)`, between the return type and any capture clause
    std::vector<where_item> where_clause{};
    // `fn<'a, 'b: 'a>(...)`
    std::vector<region_param> region_params{};

    // Parse the function as a value. Meant for the parser LUT
    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic> {
        return parse(parser, false);
    }
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_extern)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `where item, item, ...`, starting on `where`
[[nodiscard]] auto parse_where_clause(ast::parser& parser)
    -> stdx::result<std::vector<where_item>, syntax::diagnostic>;

// An identifier used as an expression; records compile-time reads for `comptime` inference
[[nodiscard]] auto parse_identifier_reference(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;

// `@[...] fn(...) {...}`: an attribute list applied to a function literal in expression position
[[nodiscard]] auto parse_attributed_function_expr(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;

struct grouped_expr {
    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct identifier_expr {
    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;

    std::string_view name;
};

struct if_expr {
    bool                      comptime_condition;
    stdx::option<expr_handle> condition; // absent only for `if comptime { ... }`
    stmt_handle               consequence;
    stdx::option<stmt_handle> alternate;
    stdx::option<capture_t>   payload_capture{}; // `if (x) |v|`: an unwrapped payload
    stdx::option<capture_t>   else_capture{};    // `else |e|`: the residual

    bool runs_at_runtime{false}; // `if !comptime`, the other way round

    // `if comptime a else b`: `a` under compile-time evaluation, `b` at runtime
    [[nodiscard]] auto is_evaluation_context_branch() const noexcept -> bool {
        return comptime_condition && !condition;
    }

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct index_expr {
    expr_handle array;
    expr_handle index;
    bool is_destructured{false}; // a destructuring's step, whose match reports a bad index itself

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle array)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct infinite_loop_expr {
    block_handle block;
    bool         is_unrolled{false};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_unrolled)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `@cfgValue(<pred>)` -> comptime bool, or the guard form
// `@cfgValue(<pred>, ... => <val>, ..., _ => <val>)` -> comptime T
struct cfg_value_expr {
    // Taken when any of its predicates holds
    struct guard {
        std::vector<expr_handle> predicates;
        expr_handle              value;
        bool                     force_break{false}; // trailing comma before `=>`
    };

    stdx::option<expr_handle> predicate;
    std::vector<guard>        guards;
    stdx::option<expr_handle> fallback;
    bool                      guards_force_break{false}; // trailing comma before `)`

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

#define DECLARE_INFIX_EXPRESSION(Type)                                        \
    struct Type {                                                             \
        expr_handle               lhs;                                        \
        expr_handle               rhs;                                        \
        [[nodiscard]] static auto parse(ast::parser& parser, expr_handle lhs) \
            -> stdx::result<expr_handle, syntax::diagnostic>;                 \
    };

// The operator is stored in the nodes id
DECLARE_INFIX_EXPRESSION(assignment_expr)

// The operator is stored in the nodes id
DECLARE_INFIX_EXPRESSION(binary_expr)

struct dot_expr {
    expr_handle       object;
    identifier_handle member;
    bool              is_proven{false}; // a destructuring's step into the variant its match proved
    bool is_destructured{false}; // a destructuring's step, whose match reports a bad name itself
    bool is_nested_step{false};  // one on the way to what a capture names, which it reads itself

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle outer)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

#undef DECLARE_INFIX_EXPRESSION

struct range_expr {
    stdx::option<expr_handle> lhs;
    stdx::option<expr_handle> rhs;

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct initializer_expr {
    struct initializer {
        stdx::option<implicit_access_handle> member; // Absent for a positional entry like an array
        expr_handle                          value;
        // `.|name|` in a pattern, which stands for `.name = |name|`
        bool shorthand{false};
        // A positional `value...`, which lists each value of a pack or tuple
        bool spread{false};
    };

    stdx::option<expr_handle> object_type;
    std::vector<initializer>  initializers;
    bool                      initializers_force_break{false}; // trailing comma before `}`

    // Parse assuming an object is present. Meant for the parser LUT
    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle object)
        -> stdx::result<expr_handle, syntax::diagnostic> {
        return parse(parser, stdx::option<expr_handle>{object});
    }

    // Parse the expression with a potentially empty object
    [[nodiscard]] static auto parse(ast::parser& parser, stdx::option<expr_handle> object)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `base with .{ .f = v }`: a copy of the struct `base` with the listed fields replaced
struct with_expr {
    expr_handle base;
    expr_handle overrides; // The `.{ ... }` literal, an `initializer_expr`

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle base)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct label_expr {
    stdx::option<identifier_handle> name;
    labeled_node_handle             body;

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle name)
        -> stdx::result<expr_handle, syntax::diagnostic>;

    [[nodiscard]] auto is_comptime(const AST& ast) const noexcept -> bool;

    [[nodiscard]] static auto deconstruct_body(ast::parser& parser, stmt_handle raw_stmt)
        -> stdx::result<labeled_node_handle, syntax::diagnostic>;
};

[[nodiscard]] auto parse_comptime_expr(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;

// `unroll for`/`while`/`do`/`loop`
[[nodiscard]] auto parse_unrolled_loop(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;

// `|v|` inside a pattern, or a bare `_`, which binds nothing and is spelled without bars
struct capture_pattern_expr {
    capture_t capture;
    bool      is_bare_discard{false};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `pattern |v|`: refines a value, then binds the whole of it
struct bound_pattern_expr {
    expr_handle pattern;
    capture_t   capture;

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// Whether a pattern, not a name, comes after the current token in a binding position
[[nodiscard]] auto starts_destructure_pattern(ast::parser& parser) -> bool;

struct match_expr {
    struct arm {
        // One arm may list several patterns (`a, b, 1..8 => ...`) or a single discard
        std::vector<match_pattern_handle> patterns;
        stmt_handle                       dispatch;
        bool                              force_break{false};
        stdx::option<expr_handle>         guard{};            // `pattern if cond => ...`
        bool                              is_unrolled{false}; // `unroll |x| => ...`

        // The canonical pattern used for side-table keying and diagnostic locations.
        [[nodiscard]] auto primary_pattern() const noexcept -> match_pattern_handle {
            return patterns.front();
        }
    };

    expr_handle      matcher;
    std::vector<arm> arms;
    stdx::opt_size   catch_all_idx;
    bool             is_comptime{false};
    bool             arms_force_break{false}; // trailing comma after the last arm
    bool             is_binding{false};       // stands for a destructuring's pattern
    bool             is_capture{false};       // a capture's destructuring, not a declaration's

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `x.member`, or `x.await` as an infix `.` reads it
[[nodiscard]] auto parse_member_or_await(ast::parser& parser, expr_handle outer)
    -> stdx::result<expr_handle, syntax::diagnostic>;

// `x.await`, polling the future `x` from an `async fn`
struct await_expr {
    expr_handle operand;

    // With the `await` token current
    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// The operator token (`QUESTION` / `BANG`) is stored in the node's id.
struct unwrap_expr {
    expr_handle operand;

    [[nodiscard]] static auto parse(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `x++`, `++x`, `x--` or `--x`
struct step_expr {
    expr_handle operand;
    bool        is_prefix;

    [[nodiscard]] static auto is_increment(syntax::token_type_t token) noexcept -> bool {
        return token == syntax::token_type_t::PLUS_PLUS;
    }

    // `++x` / `--x`
    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    // `x--`
    [[nodiscard]] static auto parse_postfix(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    // `x++` where nothing can follow it, and `a ++ b` concatenation otherwise
    [[nodiscard]] static auto parse_plus_plus(ast::parser& parser, expr_handle lhs)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

#define DECLARE_PREFIX_EXPRESSION(Type)                       \
    struct Type {                                             \
        expr_handle               rhs;                        \
        [[nodiscard]] static auto parse(ast::parser& parser)  \
            -> stdx::result<expr_handle, syntax::diagnostic>; \
    };

DECLARE_PREFIX_EXPRESSION(unary_expr)
DECLARE_PREFIX_EXPRESSION(reference_expr)
DECLARE_PREFIX_EXPRESSION(dereference_expr)
DECLARE_PREFIX_EXPRESSION(address_of_expr)
// `comptime <expr>`: `rhs` is evaluated at compile time
DECLARE_PREFIX_EXPRESSION(comptime_expr)
// `move x`: `rhs` names the binding whose value is taken, which leaves it undefined
DECLARE_PREFIX_EXPRESSION(move_expr)

struct implicit_access_expr {
    identifier_handle member;

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

#undef DECLARE_PREFIX_EXPRESSION

struct struct_expr {
    // Field publicity is baked into the identifier's token type
    struct field {
        identifier_handle            name;
        explicit_type_id             explicit_type;
        stdx::option<expr_handle>    default_value;
        stdx::option<attribute_list> attributes;
        // Declared `mut`: writable through a shared reference to the struct
        bool is_mutable{false};

        [[nodiscard]] constexpr auto access() const noexcept -> access_level {
            return access_of(name->get_token_type());
        }
        [[nodiscard]] constexpr auto is_public() const noexcept -> bool {
            return access() == access_level::EVERYWHERE;
        }
        [[nodiscard]] auto explicit_alignment() const noexcept -> stdx::option<expr_handle> {
            return attribute_arg(attributes, attribute_kind::ALIGN);
        }
    };

    using cfg_group        = cfg_item_group<field>;
    using member_cfg_group = cfg_item_group<member_handle>;

    std::vector<field>            fields;
    std::vector<cfg_group>        cfg_groups;
    member_list                   members;
    std::vector<member_cfg_group> member_cfg_groups;
    bool                          is_extern{false};
    bool                          is_packed{false};
    bool                          fields_force_break{false}; // trailing comma in the field list
    // The `test` blocks written among the members
    std::vector<stmt_handle> tests{};
    // The integer a `packed T(uN)` declares as its backing
    stdx::option<explicit_type_id> backing_type{};
    // The element types of a tuple, `struct { T0, T1 }`, which has no fields or members
    std::vector<explicit_type_id> elements{};
    // Whether the last element is a pack spread, `struct { H, Ts... }`
    bool spreads_pack{false};
    // An `opaque { ... }`: a type of no size, whose body holds only members
    bool is_opaque{false};
    // `struct<'r> { ... }`
    std::vector<region_param> region_params{};

    [[nodiscard]] auto is_tuple() const noexcept -> bool { return !elements.empty(); }

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic> {
        return parse(parser, false, false);
    }
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_extern, bool is_packed)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct union_expr {
    // What a union's `(...)` names as its tag
    enum class tag_kind : u8 {
        NONE,     // `extern union` / `packed union`, which have no tag
        INFERRED, // `union(enum)`, tagged by its own fields
        EXPLICIT, // `union(MyEnum)` tagged by an enum, or `union(void)` untagged
    };

    struct field {
        identifier_handle            name;
        explicit_type_id             explicit_type;
        stdx::option<attribute_list> attributes;

        [[nodiscard]] auto explicit_alignment() const noexcept -> stdx::option<expr_handle> {
            return attribute_arg(attributes, attribute_kind::ALIGN);
        }
    };

    using cfg_group        = cfg_item_group<field>;
    using member_cfg_group = cfg_item_group<member_handle>;

    std::vector<field>             fields;
    std::vector<cfg_group>         cfg_groups;
    member_list                    members;
    std::vector<member_cfg_group>  member_cfg_groups;
    bool                           is_extern{false};
    bool                           is_packed{false};
    bool                           fields_force_break{false}; // trailing comma in the field list
    tag_kind                       tag{tag_kind::NONE};
    stdx::option<explicit_type_id> tag_type; // set for `tag_kind::EXPLICIT`
    // The `test` blocks written among the members
    std::vector<stmt_handle> tests{};
    // The integer a `packed T(uN)` declares as its backing
    stdx::option<explicit_type_id> backing_type{};
    // `union<'r>(enum) { ... }`
    std::vector<region_param> region_params{};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic> {
        return parse(parser, false, false);
    }
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_extern, bool is_packed)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// `opaque`, the type itself, or `opaque { ... }` declaring a type of its own
[[nodiscard]] auto parse_opaque(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;
[[nodiscard]] auto parse_modified_struct_or_union(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic>;

[[nodiscard]] auto parse_member_block(ast::parser&                                parser,
                                      std::vector<cfg_item_group<member_handle>>& cfg_groups)
    -> stdx::result<member_list, syntax::diagnostic>;

struct interface_expr {
    // `Name: type;` (required) or `Name: type = T;` (defaulted)
    struct assoc_type {
        identifier_handle              name;
        explicit_type_id               annotation;
        stdx::option<explicit_type_id> default_type;
        stdx::option<attribute_list>   attributes{}; // only `@[cfg(...)]`
    };

    // `const N: T;` (required) or `const N: T = expr;` (defaulted).
    struct assoc_const {
        identifier_handle            name;
        explicit_type_id             explicit_type;
        stdx::option<expr_handle>    default_value;
        stdx::option<attribute_list> attributes{}; // only `@[cfg(...)]`
    };

    // Bodyless signature is a requirement; one with a body is a default method.
    struct method {
        identifier_handle            name; // Publicity hides in here
        function_handle              signature;
        stdx::option<attribute_list> attributes{};

        [[nodiscard]] constexpr auto access() const noexcept -> access_level {
            return access_of(name->get_token_type());
        }
        [[nodiscard]] constexpr auto is_public() const noexcept -> bool {
            return access() == access_level::EVERYWHERE;
        }
    };

    // Names the members of each arm, and sits before the method at its position
    using cfg_group = cfg_item_group<identifier_handle>;

    // Every member written, those of a `@cfg` arm that isn't taken included
    std::vector<assoc_type>  assoc_types;
    std::vector<assoc_const> assoc_consts;
    std::vector<method>      methods;
    // `interface : A + B { ... }`: the interfaces an implementer must implement too
    std::vector<explicit_type_id> requirements{};
    std::vector<cfg_group>        cfg_groups{};

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// A type with no expression spelling, written where a value is expected (`const D = &dyn I;`)
struct type_expr {
    explicit_type_id type;

    // Starts on `dyn`
    [[nodiscard]] static auto parse_dyn(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

struct while_loop_expr {
    expr_handle               condition;
    stdx::option<expr_handle> continuation;
    block_handle              block;
    stdx::option<stmt_handle> non_break;
    bool                      is_unrolled{false}; // `unroll while (...)`
    stdx::option<capture_t>   payload_capture{};  // `while (x) |v|`: an unwrapped payload
    stdx::option<capture_t>   else_capture{};     // `else |e|`: the residual that ended it

    [[nodiscard]] static auto parse(ast::parser& parser)
        -> stdx::result<expr_handle, syntax::diagnostic>;
    [[nodiscard]] static auto parse(ast::parser& parser, bool is_unrolled)
        -> stdx::result<expr_handle, syntax::diagnostic>;
};

// A function literal's `(...)`, from its `fn` token through the `)`
struct function_header {
    stdx::option<self_parameter>           self;
    std::vector<function_expr::parameter>  parameters;
    std::vector<function_expr::impl_bound> impl_bounds;
    bool                                   variadic{false};
    bool                                   params_force_break{false};
};

[[nodiscard]] auto parse_function_header(ast::parser& parser)
    -> stdx::result<function_header, syntax::diagnostic>;

// What a pattern takes apart is bound to first, which no source can spell
inline constexpr std::string_view DESTRUCTURED_PREFIX{"__ghoti_destructure"};

// `__ghoti_f@default1`: the hidden decl calling `fn_name` with the defaults after its first `kept`
// params
[[nodiscard]] auto default_wrapper_name(std::string_view fn_name, usize kept) -> std::string;
// The function a default wrapper's name wraps, none for any other name
[[nodiscard]] auto wrapped_name(std::string_view name) noexcept -> stdx::option<std::string_view>;

// One hidden wrapper for a defaulted function
struct default_wrapper {
    usize             kept; // The first `kept` parameters
    identifier_handle name;
    function_handle   fn;
};

// The wrappers for the function literal just parsed at `fn`, re-parsing its parameters for each so
// their defaults are nodes of their own. `keep_return_type` spells the result out instead of `auto`
[[nodiscard]] auto build_default_wrappers(ast::parser&           parser,
                                          function_handle        fn,
                                          const syntax::token_t& name_token,
                                          std::string_view       fn_name,
                                          bool                   keep_return_type)
    -> stdx::result<std::vector<default_wrapper>, syntax::diagnostic>;

// A parameter's declared name, or empty for a discarded `_`
[[nodiscard]] auto parameter_name(const AST& ast, const function_expr::parameter& param)
    -> std::string_view;

} // namespace ghoti::ast
