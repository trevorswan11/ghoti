#pragma once

#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/result.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/region.hh"
#include "syntax/error.hh"
#include "syntax/token.hh"

namespace ghoti {

namespace ast { class parser; } // namespace ast

namespace ast {

struct explicit_array_type {
    stdx::option<expr_handle> dimension;
    bool                      null_terminated;
    bool                      mut_elements;
    explicit_type_id          inner_explicit_type;
    bool                      poly_elements{false}; // `[]mut? T`: the function's `mut?`
    // `[]align(n) T`: a slice whose elements are only `n`-byte aligned
    stdx::option<expr_handle> alignment{};
};

// `^align(n) T` or `^align(n) mut T`, its modifier the pointer's: `T` only `n`-byte aligned
struct explicit_aligned_type {
    expr_handle      alignment;
    explicit_type_id pointee;
};

struct explicit_function_type {
    std::vector<explicit_type_id>  parameter_types;
    std::vector<identifier_handle> parameter_names;
    bool                           variadic;
    bool                           params_force_break{false}; // trailing comma before `)`
    explicit_type_id               explicit_return_type;
    calling_convention             conv{calling_convention::AUTO};
    bool                           has_explicit_conv{false};
    bool                           is_extern{false}; // thin C-ABI code pointer, never erased
    bool                           is_dyn_fn{false}; // spelled `dyn Fn(...)`, sugar for `fn(...)`
    bool is_impl_fn{false}; // spelled `impl Fn(...)`, a parameter's callable bound
    // `fn<'a>(...)`
    std::vector<region_param> region_params{};

    // allow_trailing_brace lets an aggregate literal's own '{' follow without misreading it
    [[nodiscard]] static auto parse(ast::parser& parser, bool allow_trailing_brace = false)
        -> stdx::result<explicit_function_type, syntax::diagnostic>;
};

// With `current == dyn`, parses `dyn Fn(name: T, ...): R` as an erased function type. Only a
// parameter list shaped like a function type qualifies, so a user `interface Fn` still resolves.
[[nodiscard]] auto try_parse_dyn_fn(ast::parser& parser, bool allow_trailing_brace = false)
    -> stdx::result<stdx::option<explicit_function_type>, syntax::diagnostic>;

// A function type's own `&`/`^` modifier rules, shared by `fn`, `extern fn`, and `dyn Fn`
[[nodiscard]] auto check_function_type_modifier(type_modifier modifier, const syntax::token_t& at)
    -> stdx::result<void, syntax::diagnostic>;

// Any expression evaluating to a type at compile time
struct explicit_expr_type {
    expr_handle expr;
};

struct explicit_dyn_type {
    struct assoc_binding {
        identifier_handle name;
        explicit_type_id  type;
    };

    explicit_type_id           interface_type;
    std::vector<assoc_binding> assoc_bindings;
    bool                       assoc_bindings_force_break{false}; // trailing comma before `)`
    bool                       bare{false}; // `I(Name = T)` in a bound, written without `dyn`
    bool negated{false}; // `!I` in a bound: an interface the type must never implement

    // With the interface's name the peek token
    [[nodiscard]] static auto parse(ast::parser& parser, bool allow_trailing_brace = false)
        -> stdx::result<explicit_dyn_type, syntax::diagnostic>;
};

// With `current == dyn`, parses `dyn I`, `dyn Fn(...): R`, or either as `dyn (I + 'r)`
[[nodiscard]] auto parse_dyn_type(ast::parser&           parser,
                                  const syntax::token_t& start,
                                  type_modifier          modifier,
                                  bool                   allow_trailing_brace = false)
    -> stdx::result<explicit_type_id, syntax::diagnostic>;

// An interface an `impl` or `where` bound names, `I(Name = T, ...)` pinning associated types
[[nodiscard]] auto parse_interface_bound(ast::parser& parser, bool allow_trailing_brace = false)
    -> stdx::result<explicit_type_id, syntax::diagnostic>;

struct explicit_type {
    [[nodiscard]] static auto parse(ast::parser& parser, bool allow_trailing_brace = false)
        -> stdx::result<explicit_type_id, syntax::diagnostic>;

    // Whether `align(` comes next, which only a pointer's or slice's alignment starts
    [[nodiscard]] static auto alignment_ahead(ast::parser& parser) -> bool;
    // `^align(n) [mut] T`, the current token its `^`, in a type or an expression
    [[nodiscard]] static auto parse_aligned_pointer(ast::parser&           parser,
                                                    const syntax::token_t& caret,
                                                    bool                   allow_trailing_brace)
        -> stdx::result<explicit_type_id, syntax::diagnostic>;
    // `[]align(n) T` or `[]'r T` in an expression, the current token its `]` and `open` its `[`
    [[nodiscard]] static auto
    parse_aligned_slice(ast::parser& parser, const syntax::token_t& open, bool null_terminated)
        -> stdx::result<explicit_type_id, syntax::diagnostic>;

    // `&'r [mut] T`, the current token its `&`, in a type or an expression
    [[nodiscard]] static auto parse_region_reference(ast::parser&           parser,
                                                     const syntax::token_t& ampersand,
                                                     bool                   allow_trailing_brace)
        -> stdx::result<explicit_type_id, syntax::diagnostic>;

    // The type after `modifier_token`, which spelled `modifier`
    [[nodiscard]] static auto parse_modified(ast::parser&           parser,
                                             const syntax::token_t& modifier_token,
                                             type_modifier          modifier,
                                             bool                   allow_trailing_brace)
        -> stdx::result<explicit_type_id, syntax::diagnostic>;

    // Parses an optionally present type and checks/advances for value initialization
    [[nodiscard]] static auto parse_opt_init(ast::parser& parser)
        -> stdx::result<std::pair<stdx::option<explicit_type_id>, bool>, syntax::diagnostic>;
};

} // namespace ast

} // namespace ghoti
