#include "ast/type.hh"

#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/parser.hh"
#include "ast/region.hh"
#include "syntax/error.hh"
#include "syntax/precedence.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

namespace {

// With `current` on an identifier, whether it labels a block (`blk: { ... }`)
[[nodiscard]] auto starts_labeled_block(ast::parser& parser) -> bool {
    if (!parser.peek_token_is(syntax::token_type_t::COLON)) { return false; }
    const ast::parser::transaction lookahead{parser};
    parser.advance();
    return parser.peek_token_is(syntax::token_type_t::LBRACE);
}

} // namespace

auto try_parse_dyn_fn(ast::parser& parser, bool allow_trailing_brace)
    -> stdx::result<stdx::option<explicit_function_type>, syntax::diagnostic> {
    const bool is_fn_sugar{[&] {
        const ast::parser::transaction lookahead{parser};
        if (!parser.peek_token_is(syntax::token_type_t::IDENT) ||
            parser.get_peek_token().slice != "Fn") {
            return false;
        }
        parser.advance();
        // Only a function type's list of regions may come between
        if (parser.peek_token_is(syntax::token_type_t::LT)) {
            while (!parser.peek_token_is(syntax::token_type_t::GT) &&
                   !parser.peek_token_is(syntax::token_type_t::END)) {
                parser.advance();
            }
            parser.advance();
        }
        if (!parser.peek_token_is(syntax::token_type_t::LPAREN)) { return false; }
        parser.advance();
        if (parser.peek_token_is(syntax::token_type_t::RPAREN)) {
            parser.advance();
            return parser.peek_token_is(syntax::token_type_t::COLON) ||
                   parser.peek_token_is(syntax::token_type_t::CALLCONV);
        }
        if (!parser.peek_token_is(syntax::token_type_t::IDENT)) { return false; }
        parser.advance();
        return parser.peek_token_is(syntax::token_type_t::COLON);
    }()};
    if (!is_fn_sugar) { return stdx::option<explicit_function_type>{}; }

    parser.advance(); // current == Fn
    auto fn_type{TRY(explicit_function_type::parse(parser, allow_trailing_brace))};
    fn_type.is_dyn_fn = true;
    return stdx::option<explicit_function_type>{std::move(fn_type)};
}

auto check_function_type_modifier(type_modifier modifier, const syntax::token_t& at)
    -> stdx::result<void, syntax::diagnostic> {
    if (modifier.is_mutable_ref() || modifier.is_mutable_ptr()) {
        return make_syntax_err("A function type is immutable; use `&fn`/`^fn` without `mut`",
                               syntax::error::ILLEGAL_FUNCTION_TYPE_MODIFIER,
                               at);
    }
    if (!(modifier.is_value() || modifier.is_ptr() || modifier.is_ref())) {
        return make_syntax_err("Functions types may only be values, references, or pointers",
                               syntax::error::ILLEGAL_FUNCTION_TYPE_MODIFIER,
                               at);
    }
    return {};
}

auto explicit_function_type::parse(ast::parser& parser, bool allow_trailing_brace)
    -> stdx::result<explicit_function_type, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto start_token{parser.get_current_token()};
    auto       region_params{TRY(try_parse_region_params(parser))};
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));

    // Parse the definition now that we're at the fn token
    std::vector<explicit_type_id>  parameter_types;
    std::vector<identifier_handle> parameter_names;
    bool                           variadic{false};
    bool                           params_force_break{false};
    if (parser.peek_token_is(syntax::token_type_t::RPAREN)) {
        parser.advance();
    } else {
        // There is no self parameter for types
        while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
               !parser.peek_token_is(syntax::token_type_t::END)) {
            if (TRY(try_parse_variadic_fn(parser))) {
                variadic = true;
                break;
            }

            // Every non-variadic parameter must be named, e.g. `fn(status: i32, done: ^bool):
            // void`, so the type reads clearly and the formatter can round-trip it.
            if (!parser.peek_token_is(syntax::token_type_t::IDENT)) {
                if (parser.peek_token_is(syntax::token_type_t::UNDERSCORE)) {
                    return make_syntax_err("Function type parameter names cannot be discarded; a "
                                           "parameter name is required",
                                           syntax::error::FN_TYPE_PARAMETER_DISCARDED,
                                           parser.get_peek_token());
                }
                return make_syntax_err(
                    "Function type parameters must be named (e.g. `fn(x: i32): i32`)",
                    syntax::error::FN_TYPE_PARAMETER_UNNAMED,
                    parser.get_peek_token());
            }
            parser.advance();
            parameter_names.emplace_back(TRY(identifier_expr::parse(parser)));
            TRY(parser.expect_peek(syntax::token_type_t::COLON));

            // There are no default values for parameters, and they must be explicitly typed
            auto type{TRY(explicit_type::parse(parser))};
            if (type.is<identifier_expr>() &&
                (type.get_token_type() == syntax::token_type_t::NORETURN))
            // noreturn is not allowed for parameters
            {
                return make_syntax_err("Function parameter types may not be marked `noreturn`",
                                       syntax::error::FN_PARAMETER_IS_NORETURN,
                                       parser.get_span_of(type));
            }

            parameter_types.emplace_back(type);
            if (!parser.peek_token_is(syntax::token_type_t::RPAREN)) {
                TRY(parser.expect_peek(syntax::token_type_t::COMMA));
                // A comma right before `)` is a trailing comma: keep one parameter per line.
                params_force_break = parser.peek_token_is(syntax::token_type_t::RPAREN);
            }
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }

    const bool has_explicit_conv{parser.peek_token_is(syntax::token_type_t::CALLCONV)};
    const auto conv{TRY(try_parse_callconv(parser))};

    // There must be a return type but there cannot be a block
    TRY(parser.expect_peek(syntax::token_type_t::COLON));
    const auto return_type{TRY(explicit_type::parse(parser, allow_trailing_brace))};
    if (!allow_trailing_brace && parser.peek_token_is(syntax::token_type_t::LBRACE)) {
        return make_syntax_err("Function types may not have a body",
                               syntax::error::EXPLICIT_FN_TYPE_HAS_BODY,
                               start_token);
    }

    return explicit_function_type{.parameter_types      = std::move(parameter_types),
                                  .parameter_names      = std::move(parameter_names),
                                  .variadic             = variadic,
                                  .params_force_break   = params_force_break,
                                  .explicit_return_type = return_type,
                                  .conv                 = conv,
                                  .has_explicit_conv    = has_explicit_conv,
                                  .region_params        = std::move(region_params)};
}

namespace {

// Whether `(Name =` comes next, which opens bindings where any other `(` calls a constructor
[[nodiscard]] auto binding_list_ahead(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    const ast::parser::transaction tx{parser};
    for (const auto next : {tt::LPAREN, tt::IDENT, tt::ASSIGN}) {
        if (!parser.peek_token_is(next)) { return false; }
        parser.advance();
    }
    return true;
}

// Whether `(` comes next and an argument follows it, as `I()` is `I` with nothing bound
[[nodiscard]] auto arguments_ahead(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    if (!parser.peek_token_is(tt::LPAREN) || binding_list_ahead(parser)) { return false; }
    const ast::parser::transaction tx{parser};
    parser.advance();
    return !parser.peek_token_is(tt::RPAREN);
}

} // namespace

auto explicit_dyn_type::parse(ast::parser& parser, bool allow_trailing_brace)
    -> stdx::result<explicit_dyn_type, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    parser.advance(); // current == first name token
    const auto  name_start{parser.get_current_token()};
    expr_handle name{TRY(identifier_expr::parse(parser))};
    {
        const ast::parser::type_expression_scope type_scope{parser};
        while (true) {
            if (parser.peek_token_is(syntax::token_type_t::DOT)) {
                parser.advance(); // current == .
                name = TRY(dot_expr::parse(parser, name));
            } else if (arguments_ahead(parser)) {
                parser.advance(); // current == (
                name = TRY(call_expr::parse(parser, name));
            } else {
                break;
            }
        }
    }
    const type_modifier value_mod{};
    const auto          interface_type{[&] {
        if (name.is<dot_expr>()) {
            return parser.add_type<dot_expr>(
                name_start, value_mod, parser.get_node<dot_expr>(*name));
        }
        if (name.is<call_expr>()) {
            return parser.add_type<call_expr>(
                name_start, value_mod, parser.get_node<call_expr>(*name));
        }
        return parser.add_type<identifier_expr>(
            name_start, value_mod, parser.get_node<identifier_expr>(*name));
    }()};

    std::vector<explicit_dyn_type::assoc_binding> assoc_bindings;
    bool                                          assoc_bindings_force_break{false};
    if (parser.peek_token_is(syntax::token_type_t::LPAREN)) {
        parser.advance(); // current == (
        while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
               !parser.peek_token_is(syntax::token_type_t::END)) {
            TRY(parser.expect_peek(syntax::token_type_t::IDENT));
            const auto binding_name{TRY(identifier_expr::parse(parser))};
            TRY(parser.expect_peek(syntax::token_type_t::ASSIGN));
            auto binding_type{TRY(explicit_type::parse(parser, allow_trailing_brace))};
            assoc_bindings.emplace_back(binding_name, binding_type);
            if (parser.peek_token_is(syntax::token_type_t::COMMA)) {
                parser.advance();
                // A comma right before `)` is a trailing comma: keep one binding per line.
                assoc_bindings_force_break = parser.peek_token_is(syntax::token_type_t::RPAREN);
            } else {
                break;
            }
        }
        TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    }
    return explicit_dyn_type{
        .interface_type             = interface_type,
        .assoc_bindings             = std::move(assoc_bindings),
        .assoc_bindings_force_break = assoc_bindings_force_break,
    };
}

namespace {

// Whether `I(Name =`, `a.I(Name =` or `I(T)(Name =` comes next, which only bindings start
[[nodiscard]] auto bindings_ahead(ast::parser& parser) -> bool {
    using tt = syntax::token_type_t;
    const ast::parser::transaction tx{parser};
    if (!parser.peek_token_is(tt::IDENT)) { return false; }
    parser.advance();
    while (true) {
        if (parser.peek_token_is(tt::DOT)) {
            parser.advance();
            if (!parser.peek_token_is(tt::IDENT)) { return false; }
            parser.advance();
            continue;
        }
        if (!parser.peek_token_is(tt::LPAREN)) { return false; }
        if (binding_list_ahead(parser)) { return true; }

        // Past the arguments a constructor is called with
        usize open{0};
        do {
            if (parser.peek_token_is(tt::END)) { return false; }
            if (parser.peek_token_is(tt::LPAREN)) { ++open; }
            if (parser.peek_token_is(tt::RPAREN)) { --open; }
            parser.advance();
        } while (open != 0);
    }
}

} // namespace

auto parse_dyn_type(ast::parser&           parser,
                    const syntax::token_t& start,
                    type_modifier          modifier,
                    bool                   allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    using tt = syntax::token_type_t;
    const bool grouped{parser.peek_token_is(tt::LPAREN)};
    if (grouped) { parser.advance(); } // current == (

    auto fn_type{TRY(try_parse_dyn_fn(parser, allow_trailing_brace))};
    if (fn_type) { TRY(check_function_type_modifier(modifier, start)); }
    stdx::option<explicit_dyn_type> dyn;
    if (!fn_type) { dyn.emplace(TRY(explicit_dyn_type::parse(parser, allow_trailing_brace))); }

    std::vector<region_name> regions;
    if (grouped) {
        if (parser.peek_token_is(tt::RPAREN)) {
            return make_syntax_err("Only a region goes in these parentheses with the interface, as "
                                   "in `dyn (I + 'r)`; write `dyn I` for one without",
                                   syntax::error::EXPECTED_REGION,
                                   parser.get_peek_token());
        }
        TRY(parser.expect_peek(tt::PLUS));
        if (!parser.peek_token_is(tt::REGION)) {
            return make_syntax_err("A `dyn` type has one interface, and what follows it is the "
                                   "region its value borrows from, as in `dyn (I + 'r)`",
                                   syntax::error::EXPECTED_REGION,
                                   parser.get_peek_token());
        }
        regions.emplace_back(TRY(parse_region(parser)));
        TRY(parser.expect_peek(tt::RPAREN));
    }

    const auto type{
        fn_type ? parser.add_type<explicit_function_type>(start, modifier, std::move(*fn_type))
                : parser.add_type<explicit_dyn_type>(start, modifier, std::move(*dyn))};
    if (!regions.empty()) { parser.get_ast().set_region_args(type, std::move(regions)); }
    return type;
}

auto parse_interface_bound(ast::parser& parser, bool allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    // `!I` asks for a type a negative impl says never implements `I`
    if (parser.peek_token_is(syntax::token_type_t::BANG)) {
        const auto negation{parser.get_peek_token()};
        parser.advance(); // current == !
        explicit_dyn_type never{
            .interface_type             = TRY(explicit_type::parse(parser, allow_trailing_brace)),
            .assoc_bindings             = {},
            .assoc_bindings_force_break = false,
            .bare                       = true,
            .negated                    = true,
        };
        return parser.add_type<explicit_dyn_type>(negation, type_modifier{}, std::move(never));
    }
    if (!bindings_ahead(parser)) { return explicit_type::parse(parser, allow_trailing_brace); }
    const auto start{parser.get_peek_token()};
    auto       bound{TRY(explicit_dyn_type::parse(parser, allow_trailing_brace))};
    bound.bare = true;
    return parser.add_type<explicit_dyn_type>(start, type_modifier{}, std::move(bound));
}

namespace {

[[nodiscard]] auto parse_alignment_ahead(ast::parser& parser) -> bool {
    if (!parser.peek_token_is(syntax::token_type_t::IDENT) ||
        parser.get_peek_token().slice != "align") {
        return false;
    }
    const ast::parser::transaction tx{parser};
    parser.advance();
    return parser.peek_token_is(syntax::token_type_t::LPAREN);
}

// `align(n)`, the peek token its `align`
[[nodiscard]] auto parse_alignment(ast::parser& parser)
    -> stdx::result<expr_handle, syntax::diagnostic> {
    parser.advance(); // current == align
    TRY(parser.expect_peek(syntax::token_type_t::LPAREN));
    parser.advance();
    const auto alignment{TRY(parser.parse_expression())};
    TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
    return alignment;
}

// An array or slice type past its `]`: a slice's `align(n)`, the element `mut`, and the element
[[nodiscard]] auto parse_array_tail(ast::parser&              parser,
                                    const syntax::token_t&    open,
                                    type_modifier             modifier,
                                    stdx::option<expr_handle> dimension,
                                    bool                      null_terminated,
                                    bool                      allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    stdx::option<region_name> region;
    if (parser.peek_token_is(syntax::token_type_t::REGION)) {
        if (dimension) {
            return make_syntax_err("An array holds its elements itself, so it has no region; "
                                   "write it on a slice, `[]'r T`, or on a reference",
                                   syntax::error::MISPLACED_REGION,
                                   parser.get_peek_token());
        }
        region = TRY(parse_region(parser));
    }

    stdx::option<expr_handle> alignment;
    if (!dimension && parse_alignment_ahead(parser)) {
        alignment.emplace(TRY(parse_alignment(parser)));
    }

    auto mut_elements{false};
    auto poly_elements{false};
    if (parser.peek_token_is(syntax::token_type_t::MUT)) {
        parser.advance();
        if (dimension) {
            return stdx::err{
                sized_array_mut_error(parser.get_current_token(), parser.get_peek_token())};
        }
        mut_elements = true;
        // `[]mut? T`
        if (parser.peek_token_is(syntax::token_type_t::QUESTION)) {
            parser.advance();
            mut_elements  = false;
            poly_elements = true;
        }
    }

    // Arrays are recursively defined
    const auto inner{TRY(explicit_type::parse(parser, allow_trailing_brace))};
    const auto type{parser.add_type<explicit_array_type>(
        open, modifier, dimension, null_terminated, mut_elements, inner, poly_elements, alignment)};
    // `&[]'r T` borrows twice, and the region is the slice's
    if (region) { parser.get_ast().set_slice_region(type, *region); }
    return type;
}

} // namespace

auto explicit_type::alignment_ahead(ast::parser& parser) -> bool {
    return parse_alignment_ahead(parser);
}

auto explicit_type::parse_region_reference(ast::parser&           parser,
                                           const syntax::token_t& ampersand,
                                           bool                   allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    using enum type_modifier::modifier;
    const auto region{TRY(parse_region(parser))};
    auto       how{REF};
    if (parser.peek_token_is(syntax::token_type_t::MUT)) {
        parser.advance();
        how = MUT_REF;
        if (parser.peek_token_is(syntax::token_type_t::QUESTION)) {
            parser.advance();
            how = POLY_REF;
        }
    }
    const auto type{
        TRY(parse_modified(parser, ampersand, type_modifier{how}, allow_trailing_brace))};
    parser.get_ast().set_borrow_region(type, region);
    return type;
}

auto explicit_type::parse_aligned_slice(ast::parser&           parser,
                                        const syntax::token_t& open,
                                        bool                   null_terminated)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    return parse_array_tail(parser, open, type_modifier{open}, stdx::none, null_terminated, false);
}

auto explicit_type::parse_aligned_pointer(ast::parser&           parser,
                                          const syntax::token_t& caret,
                                          bool                   allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    const auto    alignment{TRY(parse_alignment(parser))};
    type_modifier modifier{type_modifier::modifier::PTR};
    if (parser.peek_token_is(syntax::token_type_t::MUT)) {
        parser.advance();
        modifier = type_modifier{type_modifier::modifier::MUT_PTR};
    }
    const auto pointee{TRY(explicit_type::parse(parser, allow_trailing_brace))};
    return parser.add_type<explicit_aligned_type>(
        caret, modifier, explicit_aligned_type{alignment, pointee});
}

auto explicit_type::parse(ast::parser& parser, bool allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto nesting{TRY(parser.enter_nesting())};
    // Always check for a modifier and advance past it if present
    const auto    modifier_token{parser.get_peek_token()};
    type_modifier modifier{modifier_token};
    if (modifier_token.type == syntax::token_type_t::MUT) {
        parser.advance();
        modifier = TRY(type_modifier::parse(parser, modifier_token));
    } else if (!modifier.is_value()) {
        parser.advance();
    }

    if (modifier_token.type == syntax::token_type_t::CARET && parse_alignment_ahead(parser)) {
        return parse_aligned_pointer(parser, modifier_token, allow_trailing_brace);
    }
    if (parser.peek_token_is(syntax::token_type_t::REGION) && !modifier.is_value()) {
        if (modifier_token.type == syntax::token_type_t::BW_AND) {
            return parse_region_reference(parser, modifier_token, allow_trailing_brace);
        }
        return make_syntax_err(modifier.is_ref()
                                   ? "A reference's region comes right after its `&`: `&'r mut T`"
                                   : "A raw pointer isn't checked, so it has no region; only a "
                                     "reference or a slice has one",
                               syntax::error::MISPLACED_REGION,
                               parser.get_peek_token());
    }
    return parse_modified(parser, modifier_token, modifier, allow_trailing_brace);
}

auto explicit_type::parse_modified(ast::parser&           parser,
                                   const syntax::token_t& modifier_token,
                                   type_modifier          modifier,
                                   bool                   allow_trailing_brace)
    -> stdx::result<explicit_type_id, syntax::diagnostic> {

    // `impl I` / `impl (A + B)` parameter sugar: parse the interface list and desugar the type to
    // `auto`, stashing the bound for `function_expr::parse` to attach to its parameter.
    if (parser.peek_token_is(syntax::token_type_t::IMPL)) {
        parser.advance(); // current == impl
        const auto impl_token{parser.get_current_token()};
        if (!parser.impl_sugar_allowed()) {
            return make_syntax_err("`impl` may only be a parameter's or a return type",
                                   syntax::error::MISPLACED_IMPL_TYPE,
                                   impl_token);
        }
        ast::parser::impl_requirement bound;
        auto&                         interfaces{bound.interfaces};
        // `impl Fn(...): R`: any callable with exactly that signature, `auto` where it deduces
        if (auto fn_type{TRY(try_parse_dyn_fn(parser, allow_trailing_brace))}) {
            fn_type->is_dyn_fn  = false;
            fn_type->is_impl_fn = true;
            interfaces.emplace_back(parser.add_type<explicit_function_type>(
                impl_token, type_modifier{impl_token}, std::move(*fn_type)));
        } else if (parser.peek_token_is(syntax::token_type_t::LPAREN)) {
            parser.advance(); // current == (
            while (!parser.peek_token_is(syntax::token_type_t::RPAREN) &&
                   !parser.peek_token_is(syntax::token_type_t::END)) {
                const auto item_token{parser.get_peek_token()};
                if (parser.peek_token_is(syntax::token_type_t::REGION)) {
                    bound.regions.emplace_back(TRY(parse_region(parser)));
                } else if (auto fn_item{TRY(try_parse_dyn_fn(parser, allow_trailing_brace))}) {
                    fn_item->is_dyn_fn  = false;
                    fn_item->is_impl_fn = true;
                    interfaces.emplace_back(parser.add_type<explicit_function_type>(
                        item_token, type_modifier{}, std::move(*fn_item)));
                } else {
                    interfaces.emplace_back(
                        TRY(parse_interface_bound(parser, allow_trailing_brace)));
                }
                if (parser.peek_token_is(syntax::token_type_t::PLUS)) {
                    parser.advance();
                } else {
                    break;
                }
            }
            TRY(parser.expect_peek(syntax::token_type_t::RPAREN));
        } else {
            interfaces.emplace_back(TRY(parse_interface_bound(parser, allow_trailing_brace)));
        }
        parser.set_pending_impl_bound(std::move(bound));

        // The resolver infers the concrete type from the call argument and enforces the interface
        // bound.
        const syntax::token_t auto_token{
            syntax::token_type_t::AUTO_TYPE, "auto", modifier_token.line, modifier_token.column};
        return parser.add_type<identifier_expr>(auto_token, modifier, identifier_expr{"auto"});
    }

    // `dyn I` is an unsized interface object; the modifier (`&` / `^`) wraps it as a fat pointer.
    if (parser.peek_token_is(syntax::token_type_t::DYN)) {
        parser.advance(); // current == dyn
        return parse_dyn_type(parser, modifier_token, modifier, allow_trailing_brace);
    }

    // The array dimension of a type are only present conditionally
    if (parser.peek_token_is(syntax::token_type_t::LBRACKET)) {
        parser.advance();

        auto                      null_terminated{false};
        stdx::option<expr_handle> dimension;
        if (parser.peek_token_is(syntax::token_type_t::NULL_TERMINATED)) {
            parser.advance();
            null_terminated = true;
        } else if (!parser.peek_token_is(syntax::token_type_t::RBRACKET)) {
            parser.advance();
            // An array's length is fixed at compile time, so a parameter it reads is too
            const ast::parser::array_length_scope length_scope{parser};
            dimension.emplace(TRY(parser.parse_expression()));

            // The null terminated marker comes after the size for explicitly sized types
            if (parser.peek_token_is(syntax::token_type_t::NULL_TERMINATED)) {
                parser.advance();
                null_terminated = true;
            }
        }
        TRY(parser.expect_peek(syntax::token_type_t::RBRACKET));
        return parse_array_tail(
            parser, modifier_token, modifier, dimension, null_terminated, allow_trailing_brace);
    }

    if (!type_modifier{parser.get_peek_token()}.is_value()) {
        // Don't advance since the parser does it implicitly here (costs two modifier queries)
        const auto inner{TRY(explicit_type::parse(parser, allow_trailing_brace))};
        return parser.add_type<explicit_type_id>(modifier_token, modifier, inner);
    }

    // Otherwise the type has to be a 'simple' function or ident
    const auto& peek_token{parser.get_peek_token()};
    if (peek_token.is_valid_ident()) {
        // It's trivial to catch these syntactic errors here
        if (!modifier.is_value()) {
            switch (peek_token.type) {
            case syntax::token_type_t::TYPE_TYPE:
                return make_syntax_err("Explicit `type` type cannot have a modifier",
                                       syntax::error::ILLEGAL_TYPE_TYPE_MODIFIER,
                                       modifier_token);
            case syntax::token_type_t::VOID_TYPE:
                return make_syntax_err("Explicit `void` type cannot have a modifier",
                                       syntax::error::ILLEGAL_VOID_TYPE_MODIFIER,
                                       modifier_token);
            case syntax::token_type_t::NORETURN:
                return make_syntax_err("Explicit `noreturn` type cannot have a modifier",
                                       syntax::error::ILLEGAL_NORETURN_TYPE_MODIFIER,
                                       modifier_token);
            default: break;
            }
        }

        parser.advance();
        // Indexing (`Ts[0]`) and a labeled block (`blk: { ... }`) compute the type
        const bool computed{parser.peek_token_is(syntax::token_type_t::LBRACKET) ||
                            starts_labeled_block(parser)};
        // Manually dispatch to prevent weird consumption. `A || B` merges enums into a type
        if (computed || region_args_ahead(parser) ||
            parser.peek_token_is(syntax::token_type_t::DOT) ||
            parser.peek_token_is(syntax::token_type_t::LPAREN) ||
            parser.peek_token_is(syntax::token_type_t::PIPE_PIPE)) {
            const ast::parser::type_expression_scope type_scope{parser};
            const ast::parser::compile_time_scope    cx_scope{parser, computed};
            auto parsed{TRY(parser.parse_expression(syntax::bind_precedence::TYPE))};
            // `A || B` binds looser than a type expression, so its chain is read here
            while (parser.peek_token_is(syntax::token_type_t::PIPE_PIPE)) {
                parser.advance();
                parsed = TRY(binary_expr::parse(parser, parsed));
            }
            const auto named{[&](explicit_type_id type) {
                const auto args{parser.get_ast().region_args_of(*parsed)};
                if (!args.empty()) {
                    parser.get_ast().set_region_args(type, {args.begin(), args.end()});
                }
                return type;
            }};
            if (parsed.is<identifier_expr>()) {
                return named(parser.add_type<identifier_expr>(
                    modifier_token, modifier, parser.get_node<identifier_expr>(*parsed)));
            }
            if (parsed.is<dot_expr>()) {
                return named(parser.add_type<dot_expr>(
                    modifier_token, modifier, parser.get_node<dot_expr>(*parsed)));
            }

            if (parsed.is<call_expr>()) {
                return parser.add_type<call_expr>(
                    modifier_token, modifier, parser.get_node<call_expr>(*parsed));
            }

            return parser.add_type<explicit_expr_type>(
                modifier_token, modifier, explicit_expr_type{parsed});
        }

        const auto ident{TRY(identifier_expr::parse(parser))};
        return parser.add_type<identifier_expr>(
            modifier_token, modifier, parser.get_node<identifier_expr>(*ident));
    }

    // The inner type is limited to functions and user-defined types
    const auto type_start{parser.get_current_token()};
    const bool is_extern_fn{[&] {
        if (!parser.peek_token_is(syntax::token_type_t::EXTERN)) { return false; }
        ast::parser::transaction lookahead{parser};
        parser.advance();
        if (!parser.peek_token_is(syntax::token_type_t::FUNCTION)) { return false; }
        lookahead.commit();
        return true;
    }()};
    if (is_extern_fn || parser.peek_token_is(syntax::token_type_t::FUNCTION)) {
        parser.advance();
        auto fn_type{TRY(explicit_function_type::parse(parser, allow_trailing_brace))};
        fn_type.is_extern = is_extern_fn;
        TRY(check_function_type_modifier(modifier, type_start));
        return parser.add_type<explicit_function_type>(modifier_token, modifier, fn_type);
    }

    // The user-defined types can be handled by parsing any expression and verifying it
    parser.advance();
    if (parser.current_token_is(syntax::token_type_t::END)) {
        return make_syntax_err("Expected a type, found the end of input",
                               syntax::error::MISSING_EXPLICIT_TYPE,
                               type_start);
    }

    // Parse at TYPE precedence so a following `= <init>` is not  absorbed into an assignment
    const ast::parser::type_expression_scope type_scope{parser};
    const ast::parser::compile_time_scope    cx_scope{parser, true};
    stdx::option<explicit_type_id>           id;
    const auto user{TRY(parser.parse_expression(syntax::bind_precedence::TYPE))};
    switch (user->get_kind()) {
    case node_kind::STRUCT_EXPRESSION:
        id.emplace(parser.add_type<struct_expr>(
            modifier_token, modifier, parser.get_node<struct_expr>(*user)));
        break;
    case node_kind::ENUM_EXPRESSION:
        id.emplace(parser.add_type<enum_expr>(
            modifier_token, modifier, parser.get_node<enum_expr>(*user)));
        break;
    case node_kind::UNION_EXPRESSION:
        id.emplace(parser.add_type<union_expr>(
            modifier_token, modifier, parser.get_node<union_expr>(*user)));
        break;
    case node_kind::INTERFACE_EXPRESSION:
        id.emplace(parser.add_type<interface_expr>(
            modifier_token, modifier, parser.get_node<interface_expr>(*user)));
        break;
    default: break;
    }

    if (id) {
        // A tuple is a type like any other, so `&struct { T, U }` views one
        const auto tuple{parser.get_ast().get_as_opt<struct_expr>(*user)};
        if (!modifier.is_value() && !(tuple && tuple->is_tuple())) {
            return make_syntax_err(
                "A struct, union, enum, or interface literal cannot take a type modifier",
                syntax::error::ILLEGAL_MODIFIED_TYPE_LITERAL,
                type_start);
        }
        return *id;
    }

    // A literal can never be a type
    if (user.any<int_literal_expr,
                 float_literal_expr,
                 string_expr,
                 bool_expr,
                 nullptr_expr,
                 undefined_expr,
                 unreachable_expr>()) {
        return make_syntax_err("Expected a type", syntax::error::ILLEGAL_EXPLICIT_TYPE, type_start);
    }

    // Anything else is an expression computing the type (`if (c) A else B`, `match (k) { ... }`)
    return parser.add_type<explicit_expr_type>(modifier_token, modifier, explicit_expr_type{user});
}

namespace {

// Parses the explicit type if present and checks for an upcoming assignment for init
[[nodiscard]] auto parse_type_and_initializer(ast::parser& parser)
    -> stdx::result<std::pair<stdx::option<explicit_type_id>, bool>, syntax::diagnostic> {
    if (parser.peek_token_is(syntax::token_type_t::ASSIGN)) {
        parser.advance();
        return std::pair{stdx::none, true};
    }

    if (parser.peek_token_is(syntax::token_type_t::COLON)) {
        parser.advance();
        const auto explicit_type{TRY(explicit_type::parse(parser))};
        if (parser.peek_token_is(syntax::token_type_t::ASSIGN)) {
            parser.advance();
            return std::pair{explicit_type, true};
        }
        return std::pair{explicit_type, false};
    }

    return stdx::err{parser.peek_error(syntax::token_type_t::COLON)};
}

} // namespace

auto explicit_type::parse_opt_init(ast::parser& parser)
    -> stdx::result<std::pair<stdx::option<explicit_type_id>, bool>, syntax::diagnostic> {
    PROFILE_FINE_FUNCTION();
    const auto [type, initialized]{TRY(parse_type_and_initializer(parser))};

    // Advance again to prepare for rhs
    if (initialized) { parser.advance(); }
    return std::pair{type, initialized};
}

} // namespace ghoti::ast
